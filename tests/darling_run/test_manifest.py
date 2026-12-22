# SPDX-License-Identifier: GPL-3.0-or-later
"""The nightly file check against real files and a manifest the C++ code wrote."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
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

    def differs(self, expected):
        with self.assertRaises(nightly.Refused) as caught:
            self.check()
        message = str(caught.exception)
        self.assertTrue(message.startswith(f"Nothing was started: the files of the Darling nightly {NAME} "), message)
        self.assertIn(expected, message)
        self.assertIn(f"install {NAME} again. Your prefix and its record stay valid.", message)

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

    def test_stopping_ends_the_comparison_inside_a_file(self):
        self.write("top", b"x" * (1 << 20))
        asked = []
        stop = lambda: asked.append(None) or len(asked) > 12
        with self.assertRaisesRegex(nightly.Refused, "Cancelled"), patch.object(manifest.os, "read", wraps=os.read) as read:
            self.check(stop)
        self.assertLess(read.call_count, 12)
        with self.assertRaisesRegex(nightly.Refused, "Cancelled"):
            self.check(lambda: True)


if __name__ == "__main__":
    unittest.main()
