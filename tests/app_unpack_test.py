#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for tools/app-unpack.py on synthetic archives and packages."""
import gzip
import importlib.util
import io
import lzma
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import tracemalloc
import unittest
import warnings
import zipfile
import zlib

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


def xar(files, edit=lambda toc: toc, header=None, gzipped=()):
    """A XAR archive. files: {path: bytes, or None for a folder}; names in gzipped are stored as zlib streams."""
    heap, tree = bytearray(), {}
    for path, data in files.items():
        node = tree
        *folders, name = path.split("/")
        for folder in folders:
            node = node.setdefault(folder, {})
        if data is None:
            node.setdefault(name, {})
            continue
        stored = zlib.compress(data) if path in gzipped else data
        style = "application/x-gzip" if path in gzipped else "application/octet-stream"
        node[name] = (f"<data><offset>{len(heap)}</offset><length>{len(stored)}</length><size>{len(data)}</size>"
                      f'<encoding style="{style}"/></data>')
        heap += stored

    def listing(node):
        return "".join(
            f"<file><name>{name}</name><type>directory</type>{listing(item)}</file>" if isinstance(item, dict)
            else f"<file><name>{name}</name><type>file</type>{item}</file>" for name, item in node.items())

    toc = edit(f"<xar><toc>{listing(tree)}</toc></xar>").encode()
    packed = zlib.compress(toc)
    header = header or {}
    return struct.pack(">4sHHQQI", header.get("magic", b"xar!"), 28, header.get("version", 1),
                       header.get("packed", len(packed)), header.get("unpacked", len(toc)), 1) + packed + heap


def pbzx(data, chunk=64, raw=()):
    out = b"pbzx" + struct.pack(">Q", chunk)
    for number, start in enumerate(range(0, len(data), chunk)):
        part = data[start:start + chunk]
        stored = part if number in raw else lzma.compress(part)
        assert number in raw or len(stored) != len(part)
        out += struct.pack(">QQ", len(part), len(stored)) + stored
    return out


class XarTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = folder.name

    def read(self, data, **options):
        path = os.path.join(self.folder, "a.pkg")
        Path(path).write_bytes(data)
        with open(path, "rb") as source:
            files = unpack.xar_files(source, **options)
            unpack.components(files)
            return {"/".join(k): b"".join(unpack.content(source, v)) for k, v in files.items()}

    def refused(self, fragment, data, **options):
        with self.subTest(fragment=fragment), self.assertRaisesRegex(unpack.Refused, fragment):
            self.read(data, **options)

    def test_component_and_product(self):
        files = {"PackageInfo": b"info", "Payload": b"load" * 9, "Scripts": b"never"}
        self.assertEqual(self.read(xar(files, gzipped=("PackageInfo",))), files)
        product = {"Distribution": b"d", "A.pkg/PackageInfo": b"i", "A.pkg/Payload": b"p", "Resources": None}
        self.assertEqual(self.read(xar(product)), {k: v for k, v in product.items() if v is not None})
        self.assertEqual(unpack.components({("x", "Payload"): None, ("A.pkg", "d", "Payload"): None}), [])

    def test_the_archive_is_vetted(self):
        good = {"PackageInfo": b"info", "Payload": b"load"}

        def changed(old, new):
            return xar(good, edit=lambda toc: toc.replace(old, new, 1))

        self.refused("not a XAR", xar(good, header={"magic": b"PK\3\4"}))
        self.refused("not a XAR", b"xar!")
        self.refused("unknown version", xar(good, header={"version": 2}))
        for size in ("packed", "unpacked"):
            self.refused("too large", xar(good, header={size: 1 << 40}))
        # A header that understates the size does not raise the limit.
        self.refused("too large", xar(good, edit=lambda t: t + " " * 5000, header={"unpacked": 10}), max_toc=1000)
        self.refused("too large", xar(good, edit=lambda t: t + " " * (5 << 20)))
        self.refused("contents is cut off", xar(good, header={"packed": 20}))
        self.refused("it is cut off", xar(good)[:40])
        self.refused("document type", changed("<xar>", '<!DOCTYPE xar [<!ENTITY a "b">]><xar>'))
        self.refused("no table", xar(good, edit=lambda t: "<xar/>"))
        self.refused("outside the archive", xar(good)[:-1])
        self.refused("overlap", changed("<offset>4<", "<offset>3<"))
        self.refused("not a number", changed("<offset>4<", "<offset>-4<"))
        for name in ("..", "a/b", "a\\b", ""):
            self.refused("unsafe entry name", changed(">Payload<", f">{name}<"))
        self.refused("unsafe entry name", changed("<name>", '<name enctype="base64">'))
        self.refused("too long", changed(">Payload<", f">{'a' * 256}<"))
        self.refused("duplicate", changed(">Payload<", ">packageinfo<"))
        self.refused("special file", changed("<type>file<", "<type>symlink<"))
        self.refused("too many entries", xar(good), max_entries=1)
        self.refused("without its PackageInfo", xar({"Payload": b"x"}))
        self.refused("unknown compression", changed("application/octet-stream", "application/x-bzip2"))
        self.refused("cut off", xar(good, gzipped=("Payload",), edit=lambda t: t.replace("<length>12<", "<length>9<")))

    def test_payload_compressions(self):
        data = bytes(range(256)) * 3

        def load(stored, **options):
            return b"".join(unpack.payload([stored[i:i + 7] for i in range(0, len(stored), 7)], **options))

        self.assertEqual(load(gzip.compress(data)), data)
        self.assertEqual(load(pbzx(data, chunk=100, raw=(1, 7))), data)
        head = b"pbzx" + struct.pack(">Q", 1024)
        packed = lzma.compress(data)

        def chunk(size, stored):
            return head + struct.pack(">QQ", size, len(stored)) + stored

        for fragment, stored in (("unknown compression", data), ("unknown compression", b"BZh9" + data),
                                 ("cut off", gzip.compress(data)[:-9]), ("payload is cut off", head + b"short"),
                                 ("cut off", pbzx(data)[:-5]), ("damaged or needs", chunk(len(data), data[:40])),
                                 ("longer than", chunk(len(data) - 1, packed)),
                                 ("not as long", chunk(len(data) + 1, packed)),
                                 ("not as long", chunk(len(data), packed[:-8])),
                                 ("not as long", chunk(len(data), packed + b"tail"))):
            with self.subTest(fragment=fragment), self.assertRaisesRegex(unpack.Refused, fragment):
                load(stored)
        with self.assertRaisesRegex(unpack.Refused, "too much memory"):
            load(pbzx(data), memory=1000)

    def test_decompression_is_bounded(self):
        data = bytes(8 << 20)
        for stored in (gzip.compress(data), b"pbzx" + struct.pack(">Q", len(data)) +
                       struct.pack(">QQ", len(data), len(lzma.compress(data))) + lzma.compress(data)):
            pieces = [len(piece) for piece in unpack.payload([stored])]
            self.assertEqual((sum(pieces), max(pieces)), (len(data), unpack.CHUNK))


if __name__ == "__main__":
    unittest.main()
