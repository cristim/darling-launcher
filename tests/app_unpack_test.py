#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for tools/app-unpack.py on synthetic archives."""
import importlib.util
import io
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import tracemalloc
import unittest
import warnings
import zipfile

SCRIPT = Path(__file__).resolve().parents[1] / "tools/app-unpack.py"
spec = importlib.util.spec_from_file_location("app_unpack", SCRIPT)
unpack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(unpack)


def entry(name, mode=0, compress=zipfile.ZIP_DEFLATED):
    info = zipfile.ZipInfo(name)
    info.external_attr, info.compress_type = mode << 16, compress
    return info


def archive(*entries, app=True):
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w") as z, warnings.catch_warnings():
        warnings.simplefilter("ignore")  # duplicate names are the point
        for item in ([entry("Payload/A.app/x")] if app else []) + list(entries):
            z.writestr(entry(item) if isinstance(item, str) else item, b"data")
    return zipfile.ZipFile(data)


class UnpackTest(unittest.TestCase):
    def refused(self, fragment, *entries, **options):
        with self.subTest(fragment=fragment, entries=[getattr(e, "filename", e) for e in entries]):
            with self.assertRaisesRegex(unpack.Refused, fragment):
                unpack.vet(archive(*entries, app=options.pop("app", True)), **options)

    def test_every_entry_is_vetted(self):
        for name in ("/etc/x", "Payload/A.app/../../x", "Payload//x", "./x", "Payload\\x", "a\nb", "a\x7fb"):
            self.refused("unsafe entry name", name)
        for kind in (stat.S_IFLNK, stat.S_IFIFO, stat.S_IFCHR, stat.S_IFSOCK):
            self.refused("special file", entry("outside", kind | 0o644))
        self.refused("unknown compression", entry("y", compress=zipfile.ZIP_BZIP2))
        for pair in (("y", "y"), ("Payload/A.app/y", "Payload/A.app/Y"), ("d/a", "D/b"), ("d", "d/a"), ("d/", "d"),
                     ("d/", "d/"), ("\u00e9", "e\u0301")):
            self.refused("duplicate", *pair)
        for flag in (0x1, 0x40):
            encrypted = archive()
            encrypted.infolist()[0].flag_bits |= flag
            with self.assertRaisesRegex(unpack.Refused, "encrypted zip entry"):
                unpack.vet(encrypted)
        self.refused("too many entries", "y", max_entries=1)
        self.refused("more than is allowed", "y", max_bytes=7)
        self.refused("exactly one app", "Payload/B.app/x")
        self.refused("exactly one app", "Payload/A.app", "iTunesMetadata.plist", app=False)

    def test_long_and_deep_names_cost_little(self):
        for name in ("a" * 256, "/".join(["a" * 200] * 6), "\u00e9" * 128):
            self.refused("too long", name)
        source = archive("a/" * 10000 + "a")
        tracemalloc.start()
        try:
            with self.assertRaisesRegex(unpack.Refused, "too long"):
                unpack.vet(source)
            self.assertLess(tracemalloc.get_traced_memory()[1], 1 << 20)
        finally:
            tracemalloc.stop()
        # Folders count as entries, so deep names cannot grow the tree without bound.
        self.refused("too many entries", "a/b/c/d/e/f", max_entries=7)
        unpack.vet(archive("a/b/c/d/e/f"), max_entries=9)

    def test_deep_names_are_capped_and_not_kept(self):
        self.refused("deeply nested", "a/b/c", max_parts=5)
        entries = [entry("Payload/A.app/" + "ab/" * 300 + f"f{i}") for i in range(2000)]

        class Listed:
            def infolist(self):
                return entries

        tracemalloc.start()
        try:
            unpack.vet(Listed())
            self.assertLess(tracemalloc.get_traced_memory()[1], 4 << 20)
        finally:
            tracemalloc.stop()

    def test_a_large_app_passes(self):
        # 60,000 files with paths of 127 characters, listed only: no such archive is written.
        names = ["Payload/A.app/" + "abcdefg/" * 13 + f"f{i:08}" for i in range(60_000)]
        self.assertEqual({len(name) for name in names}, {127})

        class Listed:
            def infolist(self):
                return [entry(name) for name in names]

        app, _, chosen = unpack.vet(Listed())
        self.assertEqual((app, len(chosen)), ("A.app", 60_000))

    def test_nothing_is_written_before_go(self):
        with tempfile.TemporaryDirectory() as folder:
            ipa, out = os.path.join(folder, "a.ipa"), os.path.join(folder, "out")
            os.mkdir(out)
            with zipfile.ZipFile(ipa, "w") as z:
                z.writestr("Payload/A.app/x", b"data")
            run = subprocess.run([sys.executable, "-I", str(SCRIPT), "ipa", ipa, out], input="no\n",
                                 capture_output=True, text=True, timeout=30)
            self.assertEqual((run.returncode, run.stdout, os.listdir(out)), (1, "4 A.app\n", []))

    def test_only_the_app_is_written_with_modes_set_here(self):
        source = archive(entry("Payload/A.app/run", stat.S_IFREG | 0o6777), "Payload/A.app/d/", "iTunesMetadata.plist",
                         "Payload/other")
        app, total, chosen = unpack.vet(source)
        self.assertEqual((app, total), ("A.app", 20))
        with tempfile.TemporaryDirectory() as out:
            previous = os.umask(0)
            try:
                unpack.extract(source, chosen, out)
            finally:
                os.umask(previous)
            found = {str(p.relative_to(out)): stat.S_IMODE(p.stat().st_mode) for p in Path(out).rglob("*")}
        self.assertEqual(found, {"Payload": 0o755, "Payload/A.app": 0o755, "Payload/A.app/d": 0o755,
                                 "Payload/A.app/x": 0o644, "Payload/A.app/run": 0o755})

    def test_the_bytes_really_written_are_capped(self):
        source = archive()
        with tempfile.TemporaryDirectory() as out, self.assertRaisesRegex(unpack.Refused, "more than is allowed"):
            unpack.extract(source, unpack.vet(source)[2], out, max_bytes=3)


if __name__ == "__main__":
    unittest.main()
