# SPDX-License-Identifier: GPL-3.0-or-later
"""The nightly file check against real files and a manifest the C++ code wrote."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
sys.path.insert(0, str(HERE))
from darling_run import manifest, nightly  # noqa: E402
import manifest_fixture  # noqa: E402
from test_manifest_format import CPP_DIGEST, CPP_MANIFEST  # noqa: E402
NAME = "nightly-20261220-aaaaaaaaaa"
ODD = b'usr/lib/n\xff\n%"\\ +x'


def build(tree):
    root = os.fsencode(tree)
    at = lambda path: root + b"/" + path
    for folder in (b"a", b"a.b", b"private/etc", b"usr/lib"):
        os.makedirs(at(folder))
    files = {b"a/z": b"1", b"a-": b"2", b"top": b"old", b"usr/lib/changed.dylib": b"old", b"usr/lib/stale.dylib": b"old",
             ODD: b"odd", "usr/lib/é ~._-".encode(): b"u"}
    for path, content in files.items():
        with open(at(path), "wb") as handle:
            handle.write(content)
        os.chmod(at(path), 0o751 if path == b"top" else 0o644)
    os.symlink(b"../\xfe target", at(b"usr/link"))
    os.mkfifo(at(b"pipe"))
    os.chmod(at(b"pipe"), 0o644)
    for folder in (b"", b"a", b"a.b", b"private", b"private/etc", b"usr", b"usr/lib"):
        os.chmod(at(folder), 0o755)
    os.setxattr(at(b"a"), "user.overlay.opaque", b"y")
    os.setxattr(at(b"top"), "user.overlay.redirect", b"/o\xffld")


class Fixture(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.data = os.path.realpath(temporary.name)
        self.root = f"{self.data}/runtimes/{NAME}"
        self.tree = self.root + "/opt/darling/libexec/darling"
        self.saved = self.root + ".manifest"
        self.receipt = Path(self.root, "nightly-receipt.json")
        os.makedirs(self.tree)
        build(self.tree)

    def at(self, path):
        return os.fsencode(self.tree) + b"/" + os.fsencode(path)

    def write(self, path, content):
        with open(self.at(path), "wb") as handle:
            handle.write(content)

    def check(self, stop=lambda: False):
        return nightly.check_files([self.data], self.root + "/opt/darling/bin/darling", stop)

    def differs(self, expected, **check):
        with self.assertRaises(nightly.Refused) as caught:
            self.check(**check)
        message = str(caught.exception)
        self.assertTrue(message.startswith(f"Nothing was started: the files of the Darling nightly {NAME} "), message)
        self.assertIn(expected, message)
        self.assertIn(f"install {NAME} again. Your prefix and its record stay valid.", message)


class CppManifestTest(Fixture):
    def test_the_same_files_installed_again_pass_against_the_manifest_cpp_wrote(self):
        self.assertEqual(manifest.changes(self.tree, str(CPP_MANIFEST), CPP_DIGEST), "")
        self.write(ODD, b"ODD")
        self.assertEqual(manifest.changes(self.tree, str(CPP_MANIFEST), CPP_DIGEST), "usr/lib/n%FF%0A%25%22%5C +x was changed")


class ChangesTest(Fixture):
    def setUp(self):
        super().setUp()
        manifest_fixture.record(self.data, NAME)
        time.sleep(0.05)  # past the granularity of file times

    def hashed(self):
        opened = []
        real = manifest._Walk.hash

        def count(walk, fd, start):
            opened.append(start.st_ino)
            return real(walk, fd, start)

        with patch.object(manifest._Walk, "hash", count):
            self.assertEqual(self.check(), "checked")
        return len(opened)

    def test_an_unchanged_tree_is_not_hashed_again(self):
        self.assertEqual(self.hashed(), 0)

    def test_a_touched_or_replaced_file_with_the_same_content_is_hashed_and_passes(self):
        os.utime(self.at("top"), ns=(1, 1))
        self.assertEqual(self.hashed(), 1)
        shutil.copy2(self.at("a/z"), self.data + "/new")
        os.replace(self.data + "/new", self.at("a/z"))
        os.utime(self.at("a"))
        self.assertEqual(self.hashed(), 2)

    def test_new_content_of_the_same_size_with_the_old_time_is_found(self):
        before = os.stat(self.at("top"))
        self.write("top", b"NEW")
        os.utime(self.at("top"), ns=(before.st_atime_ns, before.st_mtime_ns))
        self.differs("are not those that were installed: top was changed. Undo the change, or move ")

    def test_each_kind_of_difference_is_named(self):
        cases = {
            "mode": (lambda: os.chmod(self.at("top"), 0o755), "top was changed"),
            "folder mode": (lambda: os.chmod(self.at("usr"), 0o700), "usr was changed"),
            "missing": (lambda: os.unlink(self.at("a/z")), "a/z was removed"),
            "extra": (lambda: self.write(b"usr/\xfd new", b""), "usr/%FD new was added"),
            "link target": (lambda: (os.unlink(self.at("usr/link")), os.symlink("lib", self.at("usr/link"))), "usr/link was changed"),
            "type": (lambda: (os.unlink(self.at("a-")), os.symlink("top", self.at("a-"))), "a- was changed"),
            "attribute added": (lambda: os.setxattr(self.at("usr"), "user.overlay.opaque", b"y"), "usr was changed"),
            "attribute value": (lambda: os.setxattr(self.at("top"), "user.overlay.redirect", b"/old"), "top was changed"),
            "unreadable": (lambda: os.chmod(self.at("top"), 0), "cannot be checked" if os.geteuid() == 0 else
                           "the files cannot be checked: 1 entries could not be scanned, first: top: Cannot open"),
        }
        for name, (change, expected) in cases.items():
            with self.subTest(name):
                shutil.rmtree(self.tree)
                os.makedirs(self.tree)
                build(self.tree)
                manifest_fixture.record(self.data, NAME)
                time.sleep(0.05)
                self.assertEqual(self.check(), "checked")
                change()
                self.differs(expected)

    def test_a_link_to_an_equal_folder_is_not_followed(self):
        os.rename(self.at("usr"), self.data + "/usr")
        os.symlink(self.data + "/usr", self.at("usr"))
        self.differs("usr was changed")

    def test_an_entry_on_another_mount_is_not_read(self):
        real = manifest._mount_id
        with patch.object(manifest, "_mount_id", lambda fd, name: real(fd, name) + (name == b"top")):
            self.differs("first: top: On another mount, not scanned")
        with patch.object(manifest, "_mount_id", lambda fd, name: None):
            self.differs("The kernel does not report mount ids")

    def test_a_damaged_or_missing_manifest_refuses(self):
        good = Path(self.saved).read_bytes()
        lines = good.splitlines(keepends=True)
        for name, content, expected in (
                ("cut", good[:-1], "Manifest is truncated or damaged"),
                ("flipped", good.replace(b'"a.b"', b'"a.c"'), "Manifest is damaged"),
                ("count", good.replace(b'"entries":15', b'"entries":14'), "Manifest is damaged"),
                ("extra line", good + lines[1], "Manifest is damaged"),
                ("not json", lines[0] + b"x\n", "Manifest is damaged"),
                ("version", good.replace(b'"version":1', b'"version":2'), "Unknown manifest version"),
                ("field", good.replace(b'{"ctime"', b'{"acl":1,"ctime"', 1), "unknown field acl"),
                ("spelling", good.replace(b'"path":"a"', b'"path":"%61"'), "bad path"),
                ("escape", good.replace(b'"path":"a"', b'"path":".."'), "bad path"),
                ("order", b"".join([lines[0], lines[2], lines[1], *lines[3:]]), "duplicate or misordered")):
            with self.subTest(name):
                Path(self.saved).write_bytes(content)
                self.differs(f"the manifest {NAME}.manifest cannot be read: ")
                self.differs(expected)
        os.unlink(self.saved)
        self.differs("cannot be read: Cannot open")
        Path(self.data, "good").write_bytes(good)
        os.symlink(self.data + "/good", self.saved)
        self.differs("cannot be read: Cannot open")

    def test_a_manifest_is_read_as_strictly_as_cpp_reads_it(self):
        good = Path(self.saved).read_bytes()
        lines = good.splitlines(keepends=True)
        sealed = lambda body, **trailer: b"".join(body) + (json.dumps(
            {"entries": len(body) - 1, "sha256": hashlib.sha256(b"".join(body)).hexdigest(), **trailer}) + "\n").encode()
        first = lambda old, new: sealed([lines[0], lines[1].replace(old, new), *lines[2:-1]])
        mode = b'"mode":%d' % json.loads(lines[1])["mode"]
        for name, content, expected in (
                ("negative mode", first(mode, b'"mode":-1'), "bad mode"),
                ("huge mode", first(mode, b'"mode":4294967296'), "bad mode"),
                ("NaN", first(b'{', b'{"needed_by":NaN,'), "Manifest is damaged"),
                ("Infinity", first(b'{', b'{"needed_by":-Infinity,'), "Manifest is damaged"),
                ("overflow", first(b'{', b'{"needed_by":1e999,'), "Manifest is damaged"),
                ("true version", sealed([lines[0].replace(b'"version":1', b'"version":true'), *lines[1:-1]]),
                 "Unknown manifest version"),
                ("true count", sealed(lines[:2], entries=True), "Manifest is damaged"),
                ("UTF-16", good.decode().encode("utf-16"), "cannot be read")):
            with self.subTest(name):
                Path(self.saved).write_bytes(content)
                self.differs(expected)
        # C++ takes a byte order mark in front of any line.
        Path(self.saved).write_bytes(sealed([b"\xef\xbb\xbf" + lines[0], *lines[1:-1]]))
        self.assertEqual(self.check(), "checked")

    def test_a_receipt_is_read_as_strictly_as_cpp_reads_it(self):
        good = self.receipt.read_bytes()
        for name, content in (("NaN", good.replace(b"{", b'{"size":NaN,')),
                              ("Infinity", good.replace(b"{", b'{"size":Infinity,')),
                              ("UTF-16", good.decode().encode("utf-16")),
                              ("UTF-16 without a mark", good.decode().encode("utf-16-le"))):
            with self.subTest(name):
                self.receipt.write_bytes(content)
                self.differs("cannot be checked: nightly-receipt.json is damaged")
        self.receipt.write_bytes(b"\xef\xbb\xbf" + good)
        self.assertEqual(self.check(), "checked")

    def test_a_manifest_that_is_not_the_recorded_one_refuses(self):
        self.receipt.write_text(json.dumps({"manifest_sha256": "0" * 64}))
        self.differs("does not describe what was installed")

    def test_the_receipt_says_whether_there_is_a_manifest(self):
        self.write("top", b"changed")
        for content in ({"date": "20261220"}, {"manifest_sha256": ""}):
            self.receipt.write_text(json.dumps(content))
            self.assertEqual(self.check(), "no_manifest")
        self.receipt.unlink()
        self.assertEqual(self.check(), "no_manifest")
        self.receipt.write_text("not json")
        self.differs("cannot be checked: nightly-receipt.json is damaged")
        self.receipt.unlink()
        os.symlink("/dev/null", self.receipt)
        self.differs("cannot be checked: nightly-receipt.json cannot be read")
        self.assertIsNone(nightly.check_files([self.data], "/usr/bin/darling"))

    def reset(self):
        for path in (self.tree, self.saved, self.data + "/aside"):
            if os.path.isdir(path):
                shutil.rmtree(path)
            elif os.path.lexists(path):
                os.unlink(path)
        os.makedirs(self.tree)
        build(self.tree)
        manifest_fixture.record(self.data, NAME)
        time.sleep(0.05)

    def limit(self, seconds=5):
        """A blocking open of a fifo would otherwise hang the test run."""
        def late(*_):
            raise AssertionError("the check blocked")

        self.addCleanup(signal.signal, signal.SIGALRM, signal.signal(signal.SIGALRM, late))
        self.addCleanup(signal.alarm, 0)
        signal.alarm(seconds)

    def before_open(self, name, swap):
        """Runs swap between the walk's look at name and its open of it."""
        real, done = manifest._mount_id, []

        def look(fd, entry):
            if entry == name and not done:
                done.append(swap())
            return real(fd, entry)

        return patch.object(manifest, "_mount_id", look)

    def replace(self, path, make):
        os.rename(self.at(path), self.data + "/aside")
        make(self.at(path))

    def test_what_is_swapped_before_it_is_opened_is_not_read(self):
        def other_file(path):
            Path(os.fsdecode(path)).write_bytes(b"NEW")

        def other_folder(path):
            os.mkdir(path)
            other_file(path + b"/extra")

        link = lambda path: os.symlink(self.data + "/aside", path)
        for label, name, make, expected in (
                ("file", "top", other_file, "first: top: Changed during the scan"),
                ("folder", "usr", other_folder, "first: usr: Changed during the scan"),
                ("link", "top", link, "first: top: Cannot open"),
                ("fifo", "top", os.mkfifo, "first: top: Changed during the scan")):
            with self.subTest(label):
                self.reset()
                self.limit()
                with self.before_open(os.fsencode(name), lambda: self.replace(name, make)):
                    self.differs(expected)

    def test_a_file_that_changes_while_it_is_hashed_is_not_trusted(self):
        real = os.read
        for label, after_end, change in (("rewritten", True, b"NEW"), ("growing", False, b"more")):
            with self.subTest(label):
                self.reset()
                os.utime(self.at("top"), ns=(1, 1))  # so that it is hashed
                reads = []

                def read(fd, size):
                    chunk = real(fd, size)
                    reads.append(chunk)
                    if after_end and not chunk:
                        self.write("top", change)
                    elif not after_end and len(reads) < 50:
                        with open(self.at("top"), "ab") as handle:
                            handle.write(change)
                    return chunk

                with patch.object(manifest.os, "read", read):
                    self.differs("first: top: Changed while it was hashed")
                self.assertLess(len(reads), 4)  # a growing file is not chased
        # A filesystem may give less than the size it reports.
        self.reset()
        os.utime(self.at("top"), ns=(1, 1))
        with patch.object(manifest.os, "read", lambda fd, size: b""):
            self.differs("first: top: Changed while it was hashed")

    def test_a_file_added_to_a_folder_after_it_was_listed_is_noticed(self):
        with self.before_open(b"z", lambda: self.write("a/new", b"")):
            self.differs("first: a: Changed during the scan")

    def test_a_fifo_in_place_of_the_manifest_or_receipt_does_not_block(self):
        for label, path, expected in (("manifest", self.saved, "cannot be read: Cannot open"),
                                      ("receipt", self.receipt, "nightly-receipt.json cannot be read")):
            with self.subTest(label):
                self.reset()
                os.unlink(path)
                os.mkfifo(path)
                self.limit()
                self.differs(expected)

    def test_a_file_is_hashed_when_any_of_size_times_or_inode_differs(self):
        saved = Path(self.saved).read_bytes().splitlines(keepends=True)
        for key in ("size", "mtime", "ctime", "inode"):
            with self.subTest(key):
                body = list(saved[:-1])
                at = next(i for i, line in enumerate(body) if b'"path":"top"' in line)
                entry = json.loads(body[at])
                entry[key] += 1
                body[at] = (json.dumps(entry) + "\n").encode()
                trailer = {"entries": len(body) - 1, "sha256": hashlib.sha256(b"".join(body)).hexdigest()}
                Path(self.saved).write_bytes(b"".join(body) + (json.dumps(trailer) + "\n").encode())
                self.assertEqual(self.hashed(), 1)

    def test_a_folder_that_cannot_be_listed_or_is_too_deep_refuses(self):
        real, listed = os.listdir, []

        def fail(fd):
            listed.append(fd)
            if len(listed) == 2:  # the first folder below the tree
                raise PermissionError(13, "Permission denied")
            return real(fd)

        with patch.object(manifest.os, "listdir", fail):
            self.differs("could not be scanned, first: a: Cannot list: Permission denied")
        with patch.object(manifest, "MAX_DEPTH", 2):
            self.differs("2 entries could not be scanned, first: private/etc: Too deeply nested")
        with patch.object(manifest, "MAX_DEPTH", 3):
            self.assertEqual(self.check(), "checked")

    def test_stopping_ends_the_comparison_inside_a_file(self):
        self.write("top", b"x" * (1 << 20))
        asked = []
        stop = lambda: asked.append(None) or len(asked) > 12
        with self.assertRaisesRegex(nightly.Refused, "Cancelled"), patch.object(manifest.os, "read", wraps=os.read) as read:
            self.check(stop)
        self.assertLess(read.call_count, 12)
        with self.assertRaisesRegex(nightly.Refused, "Cancelled"):
            self.check(lambda: True)


class Programs(Fixture):
    """The cases tests/nightlyinstall_test.cpp runs too."""

    def programs(self):
        """bin/ with one program that the receipt lists, and no file manifest."""
        folder = Path(self.root, "opt/darling/bin")
        folder.mkdir()
        (folder / "darling").write_text("darling")
        self.receipt.write_text(json.dumps({"programs": {"darling": hashlib.sha256(b"darling").hexdigest()}}))
        self.assertEqual(self.check(), "no_manifest")
        return folder

    def test_a_program_that_cannot_be_read_refuses(self):
        added = self.programs() / "added"
        added.write_text("new")
        added.chmod(0)
        self.differs("the files cannot be checked: added: Cannot open")

    def test_a_stop_ends_the_comparison_of_the_programs(self):
        self.programs()
        self.differs("the files cannot be checked: Cancelled", stop=lambda: True)

    def test_what_is_inside_an_added_folder_is_not_read(self):
        sub = self.programs() / "sub"
        sub.mkdir()
        (sub / "inside").write_text("new")
        (sub / "inside").chmod(0)
        self.differs("opt/darling/bin/sub was added")

    def test_a_changed_program_is_not_started(self):
        cases = json.loads((HERE.parent / "nightly_program_cases.json").read_text())
        self.assertTrue(cases)
        for case in cases:
            with self.subTest(case["name"]):
                shutil.rmtree(self.root)
                os.makedirs(self.tree)
                build(self.tree)
                folder = Path(self.root, "opt/darling/bin")
                folder.mkdir()
                for name in ("darling", "darlingserver", "tool"):
                    (folder / name).write_text(name)
                manifest_fixture.record(self.data, NAME)
                receipt = json.loads(self.receipt.read_text())
                receipt["programs"] = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in folder.iterdir()}
                self.act(folder, case)
                if "programs" in case:
                    receipt["programs"] = case["programs"]
                if case.get("drop_programs"):
                    del receipt["programs"]
                self.receipt.write_text(json.dumps(receipt))
                if case["expect"]:
                    with self.assertRaises(nightly.Refused) as refused:
                        self.check()
                    self.assertIn(case["expect"], str(refused.exception))
                else:
                    self.assertEqual(self.check(), "checked")

    def act(self, folder, case):
        action = case.get("do")
        if not action:
            return
        path = folder / case["file"]
        if action == "change":
            before, content = path.stat(), bytearray(path.read_bytes())
            content[-1] ^= 1
            path.write_bytes(content)
            os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
        elif action == "add":
            path.write_text("new")
        elif action == "add-folder":
            path.mkdir()
            (path / "inside").write_text("new")
        elif action == "remove":
            path.unlink()
        else:
            self.assertEqual(action, "link")
            path.rename(Path(self.data, "aside"))
            path.symlink_to(Path(self.data, "aside"))


class NeverSetuid(Fixture):
    """The cases tests/nightlyruntime_test.cpp runs too."""

    def test_the_record_says_whether_a_prefix_never_ran_setuid(self):
        cases = json.loads((HERE.parent / "never_setuid_cases.json").read_text())
        self.assertTrue(cases)
        runtimes = {"nightly": self.root + "/opt/darling/bin/darling",
                    "newer": f"{self.data}/runtimes/nightly-20261221-bbbbbbbbbb/opt/darling/bin/darling",
                    "other": "/usr/local/bin/darling"}
        for number, case in enumerate(cases):
            with self.subTest(case["name"]), patch.object(nightly, "check"):
                self.run_case(case, runtimes, f"{self.data}/prefix{number}")

    def run_case(self, case, runtimes, prefix):
        folders = {"home": self.data, "custom": self.data + "/custom"}
        dirs = [folders["custom"], folders["home"]]
        records = {name: nightly._record_path(folder, prefix) for name, folder in folders.items()}
        for path in records.values():
            shutil.rmtree(path.parent, ignore_errors=True)

        def tidy():
            for path in [Path(prefix), Path(prefix, "private")]:
                if path.is_dir():
                    path.chmod(0o700)
            for path in records.values():
                if path.parent.exists():
                    path.parent.chmod(0o700)
                if path.exists():
                    path.chmod(0o600)

        try:
            for name, held in case.get("seed", {}).items():
                records[name].parent.mkdir(parents=True, exist_ok=True)
                if isinstance(held, dict):
                    records[name].write_text(json.dumps({**held, "launcher": runtimes[held["launcher"]]}))
                else:
                    records[name].write_text("{")
                    if held == "unreadable":
                        records[name].chmod(0)
            if "readonly" in case:
                records[case["readonly"]].parent.chmod(0o500)
            for start in case["starts"]:
                self.make_folder(prefix, start["folder"])
                if start.get("refused"):
                    with self.assertRaises(nightly.Refused):
                        nightly.record(dirs, runtimes[start["runtime"]], prefix)
                    continue
                nightly.record(dirs, runtimes[start["runtime"]], prefix)
                held = []
                for path in (nightly._record_path(folder, prefix) for folder in dirs):
                    try:
                        held.append(json.loads(path.read_text()).get("never_setuid", "absent")) if path.exists() else None
                    except ValueError:
                        pass  # a damaged one is left
                self.assertTrue(held)
                for value in held:
                    self.assertIs(type(value), type(start["never_setuid"]))
                    self.assertEqual(value, start["never_setuid"])
        finally:
            tidy()

    def locked(self):
        """Whether the records lock is held. tests/nightlyruntime_test.cpp probes the same file."""
        try:
            probe = os.open(self.data + "/prefix-records/.lock", os.O_RDONLY)
        except FileNotFoundError:
            return False
        try:
            fcntl.flock(probe, fcntl.LOCK_SH | fcntl.LOCK_NB)
            return False
        except BlockingIOError:
            return True
        finally:
            os.close(probe)

    def test_neither_of_two_starts_slips_between_the_read_and_the_write_of_the_other(self):
        setuid, rootless = "/usr/local/bin/darling", self.root + "/opt/darling/bin/darling"
        read = nightly._read_record
        for number, (first, second) in enumerate([(rootless, setuid), (setuid, rootless)]):
            prefix, waiting = f"{self.data}/race{number}", [second]
            os.makedirs(prefix)

            def after_read(path):
                held = read(path)
                if waiting and not self.locked():
                    nightly.record([self.data], waiting.pop(), prefix)  # it can start now, so it does
                return held

            with self.subTest(first=first), patch.object(nightly, "check"):
                with patch.object(nightly, "_read_record", after_read):
                    nightly.record([self.data], first, prefix)
                if waiting:
                    nightly.record([self.data], waiting.pop(), prefix)
                self.assertIs(json.loads(nightly._record_path(self.data, prefix).read_text())["never_setuid"], False)

    def test_a_start_waits_for_whoever_holds_the_records(self):
        prefix, contended, done = self.data + "/p", threading.Event(), threading.Event()
        os.makedirs(self.data + "/prefix-records")
        holder = os.open(self.data + "/prefix-records/.lock", os.O_RDWR | os.O_CREAT, 0o600)
        self.addCleanup(os.close, holder)
        fcntl.flock(holder, fcntl.LOCK_EX)
        flock = fcntl.flock

        def seen(fd, operation):
            if operation == fcntl.LOCK_EX:
                try:
                    flock(fd, operation | fcntl.LOCK_NB)
                    return
                except BlockingIOError:
                    contended.set()
            flock(fd, operation)

        def start():
            try:
                nightly.record([self.data + "/custom", self.data], "/usr/local/bin/darling", prefix)
                done.set()
            finally:
                contended.set()

        with patch.object(nightly.fcntl, "flock", seen):
            other = threading.Thread(target=start, daemon=True)
            other.start()
            self.assertTrue(contended.wait(30))
            self.assertFalse(done.is_set())
            self.assertFalse(nightly._record_path(self.data, prefix).exists())
            flock(holder, fcntl.LOCK_UN)
            other.join(30)
        self.assertTrue(done.is_set())

    def test_the_tools_folder_gets_its_record_and_so_does_home(self):
        custom, prefix = self.data + "/custom", self.data + "/p"
        read, held = nightly._read_record, []
        with patch.object(nightly, "_read_record", lambda path: (held.append(self.locked()), read(path))[1]):
            nightly.record([custom, self.data], "/usr/local/bin/darling", prefix)
        self.assertEqual(set(held), {True})
        home = json.loads(nightly._record_path(self.data, prefix).read_text())
        self.assertEqual(home, json.loads(nightly._record_path(custom, prefix).read_text()))
        self.assertIs(home["never_setuid"], False)

    def test_a_record_that_cannot_be_used_is_named(self):
        prefix = self.data + "/p"
        os.makedirs(prefix)
        nightly.record([self.data], "/usr/local/bin/darling", prefix)
        path = nightly._record_path(self.data, prefix)
        os.makedirs(prefix + "/private/etc")
        path.chmod(0)
        self.addCleanup(path.chmod, 0o600)
        for start in (nightly.record, nightly.start):
            with self.assertRaises(nightly.Refused) as refused:
                start([self.data], "/usr/local/bin/darling", prefix)
            self.assertIn(str(path), str(refused.exception))
            self.assertIn("readable", str(refused.exception))
        path.chmod(0o600)
        path.write_text("{")
        with self.assertRaises(nightly.Refused) as refused:
            nightly.start([self.data], "/usr/local/bin/darling", prefix)
        self.assertIn(f"The record {path} is damaged.", str(refused.exception))

    def test_a_start_keeps_what_the_launcher_wrote_and_drops_only_the_pins_nothing_needs(self):
        # The rows of aStartDropsOnlyThePinsNothingNeeds in tests/nightlyruntime_test.cpp.
        pin = "nightly-20261221-bbbbbbbbbb"
        rows = [("used", None, False, True), ("used", '{"state":"applying"}', True, True), ("used", "{", True, True),
                ("used", '{"state":"committed"}', False, True), ("empty", None, False, False),
                ("absent", None, False, False)]
        for number, (folder, journal, update_to, rollback) in enumerate(rows):
            with self.subTest(folder=folder, journal=journal):
                prefix = Path(self.data, f"pinned{number}")
                if folder != "absent":
                    prefix.mkdir()
                if folder == "used":
                    (prefix / "doc").write_text("x")
                if journal:
                    run = prefix / ".darling-launcher/updates/1"
                    run.mkdir(parents=True)
                    (run / "journal.json").write_text(journal)
                path = nightly._record_path(self.data, str(prefix))
                path.parent.mkdir(exist_ok=True)
                path.write_text(json.dumps({"launcher": "/usr/local/bin/darling", "update_to": pin,
                                            "rollback_runtime": pin, "later_field": "kept"}))
                nightly.record([self.data], "/usr/local/bin/darling", str(prefix))
                held = json.loads(path.read_text())
                self.assertEqual(("update_to" in held, "rollback_runtime" in held), (update_to, rollback))
                self.assertEqual(held["later_field"], "kept")

    def make_folder(self, prefix, state):
        folder = Path(prefix)
        if folder.is_symlink():
            folder.unlink()
        elif folder.exists():
            folder.chmod(0o700)
            if (folder / "private").exists():
                (folder / "private").chmod(0o700)
            shutil.rmtree(folder)
        if state == "dangling":
            folder.symlink_to(prefix + "-nowhere")
        elif state != "absent":
            folder.mkdir()
        if state == "files":
            (folder / "mine").write_text("u")
        if state in ("initialized", "private-unreadable"):
            (folder / "private/etc").mkdir(parents=True)
        if state == "unreadable":
            folder.chmod(0)
        if state == "private-unreadable":
            (folder / "private").chmod(0)


if __name__ == "__main__":
    unittest.main()
