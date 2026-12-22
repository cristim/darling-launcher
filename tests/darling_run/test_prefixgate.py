# SPDX-License-Identifier: GPL-3.0-or-later
"""prefixgate.py, the twin of src/prefixgate.cpp: temporary folders and a fake /proc only."""
import fcntl
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from darling_run import nightly, prefixgate  # noqa: E402

LOCK = ".darling-launcher/lock"
UPDATES = ".darling-launcher/updates"
JOURNAL = UPDATES + "/20261222-1/journal.json"


def writable(prefix):
    """Whether a writer could take the prefix now."""
    fd = os.open(os.path.join(prefix, LOCK), os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False
    finally:
        os.close(fd)


def wait_until(condition, seconds=5):
    deadline = time.monotonic() + seconds
    while not condition() and time.monotonic() < deadline:
        time.sleep(0.02)
    return condition()


def put(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


class PrefixGateTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.top = Path(os.path.realpath(temporary.name))
        self.prefix, self.proc = self.top / "prefix", self.top / "proc"
        (self.prefix / "private/etc").mkdir(parents=True)
        self.proc.mkdir()
        patched = patch.object(prefixgate, "PROC", str(self.proc))
        patched.start()
        self.addCleanup(patched.stop)

    def start(self):
        start = prefixgate.Start(str(self.prefix))
        self.addCleanup(start.unlock)
        return start

    def refused(self, code):
        with self.assertRaises(nightly.Refused) as caught:
            self.start()
        message = str(caught.exception)
        self.assertTrue(message.startswith(code + ": "), message)
        return message

    def test_an_unfinished_or_unreadable_journal_refuses(self):
        for journal in (b'{"state":"applying"}', b'{"state":"rollback-needs-decision"}', b"{}", b'{"state":"commit', b"",
                        b'["committed"]', b'{"state":["committed"]}', b'{"state":"committed","x":NaN}',
                        '{"state":"committed"}'.encode("utf-16"), b"[" * 100000, b" " * (16 << 20) + b'{"state":"committed"}'):
            with self.subTest(journal=journal[:40]):
                put(self.prefix / JOURNAL, journal)
                self.assertIn(JOURNAL, self.refused("prefix_update_unfinished"))
                self.assertTrue(writable(self.prefix))
        for journal in (b'{"state":"committed"}', b'{"state":"rolled-back"}', b'\xef\xbb\xbf{"state":"committed"}'):
            with self.subTest(journal=journal):
                put(self.prefix / JOURNAL, journal)
                start = self.start()
                self.assertFalse(writable(self.prefix))
                start.unlock()

    def test_a_journal_that_cannot_be_opened_refuses(self):
        done = self.top / "done.json"
        done.write_text('{"state":"committed"}')

        def no_permission():
            put(journal, done.read_bytes())
            journal.chmod(0)

        def linked(path, target):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(target)

        cases = {"symlink": lambda: linked(journal, done), "folder": lambda: journal.mkdir(parents=True),
                 "fifo": lambda: (journal.parent.mkdir(parents=True), os.mkfifo(journal)),
                 "linked run": lambda: linked(updates / "1", self.top), "updates is a file": lambda: put(updates, b"x"),
                 "updates is a link": lambda: linked(updates, self.top),
                 "updates is a dangling link": lambda: linked(updates, self.top / "nowhere"),
                 "a name that is not UTF-8": lambda: os.makedirs(os.fsencode(updates) + b"/\xff"),
                 "a name with a byte order mark": lambda: (updates / "\ufeff1").mkdir(parents=True)}
        if os.geteuid():
            cases["no permission"] = no_permission
        for name, make in cases.items():
            with self.subTest(name):
                self.prefix = self.top / name
                (self.prefix / "private/etc").mkdir(parents=True)
                updates, journal = self.prefix / UPDATES, self.prefix / JOURNAL
                make()
                self.assertIn(str(updates), self.refused("prefix_update_unfinished"))

    def test_stray_files_and_runs_without_a_journal_are_ignored(self):
        put(self.prefix / UPDATES / ".DS_Store", b"x")
        (self.prefix / UPDATES / "20261222-2").mkdir()
        self.start()

    def test_a_lock_that_cannot_be_used_is_not_blamed_on_a_change(self):
        (self.prefix / "elsewhere").mkdir()
        (self.prefix / ".darling-launcher").symlink_to(self.prefix / "elsewhere")
        self.assertIn(f"{self.prefix}/{LOCK} cannot be used", self.refused("prefix_lock_unusable"))
        self.assertEqual(list((self.prefix / "elsewhere").iterdir()), [])

    def test_a_writer_refuses_starts_and_starts_do_not_refuse_each_other(self):
        (self.prefix / ".darling-launcher").mkdir()
        with open(self.prefix / LOCK, "w") as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.assertIn("holds " + LOCK, self.refused("prefix_busy"))
        first, second = self.start(), self.start()
        first.unlock()
        self.assertFalse(writable(self.prefix))
        second.unlock()
        self.assertTrue(writable(self.prefix))

    def test_nothing_is_created_in_an_uninitialized_prefix(self):
        (self.prefix / "private/etc").rmdir()
        (self.prefix / "private").rmdir()
        self.start()
        prefixgate.Start(str(self.top / "missing"))
        self.assertEqual(list(self.prefix.iterdir()), [])
        self.assertFalse((self.top / "missing").exists())
        # An import that is under way there made the lock itself, and it counts.
        (self.prefix / ".darling-launcher").mkdir()
        with open(self.prefix / LOCK, "w") as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.refused("prefix_busy")

    def follow(self, script):
        start = self.start()
        process = subprocess.Popen(["/bin/sh", "-c", script])
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        start.follow(process)
        return process

    def server(self, comm, exe=None):
        put(self.proc / "4242/comm", comm)
        if exe:
            (self.proc / "4242/exe").symlink_to(exe)
        (self.prefix / ".init.pid").write_text("4242")

    def test_the_lock_is_kept_until_the_server_is_seen(self):
        process = self.follow("exec sleep 20")
        self.server(b"bash\n")  # a reused pid is not the server
        time.sleep(0.3)
        self.assertFalse(writable(self.prefix))
        put(self.proc / "4242/comm", b"darlingserver\n")
        self.assertTrue(wait_until(lambda: writable(self.prefix)))
        self.assertIsNone(process.poll())

    def test_the_executable_of_the_server_counts_before_its_name(self):
        self.server(b"darlingserver\n", "/usr/bin/bash")
        self.follow("exec sleep 20")
        time.sleep(0.3)
        self.assertFalse(writable(self.prefix))

    def test_the_lock_is_dropped_when_the_started_process_ends(self):
        process = self.follow("sleep 0.5")
        self.assertFalse(writable(self.prefix))
        self.assertTrue(wait_until(lambda: writable(self.prefix)))
        self.assertIsNotNone(process.poll())

    def test_leaving_the_block_lets_go_unless_a_process_was_followed(self):
        with prefixgate.Start(str(self.prefix)):
            self.assertFalse(writable(self.prefix))
        self.assertTrue(writable(self.prefix))
        with prefixgate.Start(str(self.prefix)) as start:
            process = subprocess.Popen(["sleep", "20"])
            self.addCleanup(process.wait)
            self.addCleanup(process.kill)
            start.follow(process)
        self.assertFalse(writable(self.prefix))
        start.unlock()

    def test_the_finished_states_are_those_of_the_c_plus_plus_launcher(self):
        source = (ROOT / "src/prefixgate.cpp").read_text()
        check = [line for line in source.splitlines() if re.search(r"\bstate\s*[!=]=", line)]
        self.assertEqual(len(check), 1, check)
        self.assertEqual(set(re.findall(r'state != "([^"]*)"', check[0])), set(prefixgate.FINISHED_STATES))
        self.assertEqual(len(re.findall(r"state\s*[!=]=", check[0])), len(prefixgate.FINISHED_STATES))


if __name__ == "__main__":
    unittest.main()
