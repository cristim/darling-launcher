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


def cpio(*entries, trailer=True):
    """An odc archive of (name, data) or (name, data, mode); str data is a link, None a folder."""
    out = b""
    for name, data, *mode in [*entries, ("TRAILER!!!", b"", 0)] if trailer else entries:
        kind = stat.S_IFDIR | 0o755 if data is None else stat.S_IFLNK | 0o755 if isinstance(data, str) else 0o100644
        data = b"" if data is None else data.encode() if isinstance(data, str) else data
        name = (name if isinstance(name, bytes) else name.encode()) + b"\0"
        fields = (0, 7, mode[0] if mode else kind, 0, 0, 2, 0)  # one inode and two links for all
        out += b"070707" + b"".join(b"%06o" % n for n in fields) + b"%011o%06o%011o" % (0, len(name), len(data))
        out += name + data
    return out


def info(where):
    return f'<pkg-info install-location="{where}"/>'.encode() if where else b"<pkg-info/>"


def package(*entries, where="/Applications", load=None, **extra):
    archive = cpio(("./A.app/x", b"data"), *entries) if load is None else load
    return xar({"PackageInfo": info(where), "Payload": gzip.compress(archive), **extra})


class PkgTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path, self.out = Path(folder.name, "a.pkg"), Path(folder.name, "out")
        self.out.mkdir()

    def unpacked(self, data):
        self.path.write_bytes(data)
        result = unpack.walk(self.path, str(self.out))
        found = {}
        for item in sorted(self.out.rglob("*")):
            top = self.out / "Payload"
            name, mode = str(item.relative_to(top)), item.lstat()
            found[name] = (os.readlink(item) if item.is_symlink() else None if item.is_dir()
                           else (item.read_bytes(), stat.S_IMODE(mode.st_mode)))
        del found["."]
        return result, found

    def refused(self, fragment, *entries, **options):
        limits = {key: options.pop(key) for key in list(options) if key.startswith("max_")}
        self.path.write_bytes(package(*entries, **options))
        with self.subTest(fragment=fragment, entries=entries), self.assertRaisesRegex(unpack.Refused, fragment):
            unpack.walk(self.path, **limits)

    def test_a_component_with_links_and_dropped_files(self):
        previous = os.umask(0)
        self.addCleanup(os.umask, previous)
        framework = "./A.app/F.framework/"
        result, found = self.unpacked(package(
            (".", None), ("./A.app", None), ("./A.app/run", b"go", stat.S_IFREG | 0o7777), ("./A.app/same", b"go"),
            ("./A.app/._x", b"apple"), ("./._A.app", b"double"), (framework + "F", "Versions/Current/F"),
            (framework + "Versions/Current", "A"), (framework + "Versions/A/F", b"lib"), ("./A.app/gone", "nowhere"),
            ("./A.app/past", "x/y"), ("./A.app/slash", "x/"), ("./A.app/case", "X"), ("./A.app/via", "gone"),
            ("./A.app/l/only", "../gone"), ("./A.app/top", "."), Scripts=b"not even gzip", Bom=b"b"))
        self.assertEqual(result, ("A.app", 4 + 2 + 2 + 5 + 6 + 18 + 1 + 3 + 7 + 3 + 2 + 1 + 4 + 7 + 1, 6))
        data = (b"data", 0o644)
        self.assertEqual(found, {
            "A.app": None, "A.app/x": data, "A.app/run": (b"go", 0o755), "A.app/same": (b"go", 0o644),
            "A.app/F.framework": None, "A.app/F.framework/F": "Versions/Current/F", "A.app/F.framework/Versions": None,
            "A.app/F.framework/Versions/Current": "A", "A.app/F.framework/Versions/A": None,
            "A.app/F.framework/Versions/A/F": (b"lib", 0o644), "A.app/l": None, "A.app/top": "."})

    def test_a_product_archive_of_the_inside_of_an_app(self):
        inner = cpio((".", None), ("./Contents/x", b"data"), ("./Contents/y", "x"))
        data = xar({"Distribution": b"<never read", "A.pkg/PackageInfo": info("/Applications/A.app/"),
                    "A.pkg/Payload": pbzx(inner + bytes(512), raw=(0,)), "B.pkg/PackageInfo": b"not xml"},
                   gzipped=("A.pkg/PackageInfo", "A.pkg/Payload"))
        result, found = self.unpacked(data)
        self.assertEqual(result, ("A.app", 5, 0))
        self.assertEqual(found["A.app/Contents/y"], "x")

    def test_what_is_refused(self):
        for name in ("./A.app/../x", "/A.app/x", "./A.app//x", "./A.app/a\nb", "./A.app/a\\b", "./A.app/._/../x"):
            self.refused("unsafe entry name", (name, b""))
        self.refused("unsafe entry name", where="/Applications/../Applications")
        for where in ("Applications", "Applications/A.app"):
            self.refused("usable install-location", where=where)
        self.refused("usable install-location", load=cpio(), PackageInfo=b"<other/>")
        self.refused("document type", PackageInfo=b'<!DOCTYPE pkg-info><pkg-info/>')
        self.refused("damaged|not", load=b"", where="/Applications")
        for where, name in (("", "./A.app/x"), ("/Library", "./A.app/x"), ("/Applications", "./x"),
                            ("/Applications", "./A/x"), ("/applications", "./A.app/x"), ("/", "./Library")):
            self.refused("outside an app", where=where, load=cpio((name, b"")))
        self.refused("outside an app", where="/", load=cpio(("./Applications", b"")))
        self.refused("outside an app", where="/", load=cpio(("./Library", None)))
        self.refused("outside an app", ("./B.app", b"file"))
        self.refused("outside an app", ("./B.app", "A.app"))
        self.refused("outside an app", ("./Other", None))
        self.refused("exactly one app", ("./B.app/x", b""))
        self.refused("exactly one app", load=cpio((".", None)))
        for kind in (stat.S_IFCHR, stat.S_IFBLK, stat.S_IFIFO, stat.S_IFSOCK):
            self.refused("special file", ("./A.app/dev", b"", kind | 0o644))
        for first, second in ((("x", b""), ("X", b"")), (("d", "x"), ("d/y", b"")), (("d/y", b""), ("d", "x")),
                              (("x", b""), ("x", b""))):
            self.refused("duplicate", *[("./A.app/" + name, data) for name, data in (first, second)])
        self.refused("unknown archive format", load=b"070701" + cpio()[6:])
        self.refused("unknown archive format", load=cpio().replace(b"000000", b" 00000", 1))
        self.refused("payload is cut off", load=cpio(("./A.app/x", b"data"), trailer=False))
        self.refused("not UTF-8", (b"./A.app/\xff", b""))
        self.refused("does not end", load=cpio((".", None)).replace(b".\0", b".."))
        self.refused("too long", ("./A.app/" + "a" * 2000, b""))
        self.refused("too long", ("./A.app/" + "a" * 256, b""))

    def test_links_stay_inside(self):
        for target in ("/etc", "", "a\nb", "..", "../x", "d/../..", "../A.app/x", "up/../x"):
            self.refused("leaves the app", ("./A.app/l", target), ("./A.app/up", "d/.."), ("./A.app/d", None))
        # Out through a link to a folder: ".." is taken from where that link leads.
        self.refused("leaves the app", ("./A.app/d/top", ".."), ("./A.app/l", "d/top/.."))
        self.refused("round in a loop", ("./A.app/l", "l"))
        self.refused("round in a loop", ("./A.app/l", "m"), ("./A.app/m", "l/x"))
        doubling = [(f"./A.app/{n}", f"{n - 1}/{n - 1}") for n in range(1, 60)]
        self.refused("round in a loop", ("./A.app/0", "."), *doubling)
        chain = [(f"./A.app/{n}", str(n - 1)) for n in range(1, unpack.MAX_HOPS + 1)]
        self.path.write_bytes(package(("./A.app/0", "x"), *chain))
        self.assertEqual(unpack.walk(self.path)[2], 0)
        self.refused("round in a loop", ("./A.app/0", "x"), *chain, ("./A.app/last", str(unpack.MAX_HOPS)))
        self.refused("link that is too long", ("./A.app/l", "a" * 1025))

    def test_links_are_followed_across_unicode_forms(self):
        _, found = self.unpacked(package(("./A.app/e\u0301/\u00e9", b""), ("./A.app/l", "\u00e9/e\u0301"),
                                         ("./A.app/m", "l"), ("./A.app/n", "E\u0301")))
        self.assertEqual((found["A.app/l"], found["A.app/m"]), ("e\u0301/\u00e9", "l"))
        self.assertNotIn("A.app/n", found)

    def test_folder_slashes_and_icon_files(self):
        _, found = self.unpacked(package(("./", None), ("./A.app/", None), ("./A.app/Icon\r", b"i"),
                                         ("./A.app/d/Icon\r", b"")))
        self.assertEqual(sorted(found), ["A.app", "A.app/x"])
        for name, data in (("./A.app/d//", None), ("./A.app/f/", b""), ("./A.app/Icon\rx", b""),
                           ("./A.app/y\r", b""), ("./A.app/Icon\r", None), ("./A.app/Icon\r", "x"),
                           ("./A.app/Icon\r/y", b"")):
            self.refused("unsafe entry name", (name, data))

    def test_every_limit(self):
        self.refused("too many entries", ("./A.app/y", b""), max_entries=1)
        self.refused("too many entries", ("./A.app/a/b/c/d", b""), max_entries=4)
        self.refused("too many entries", *[("./A.app/._y", b"")] * 9, max_entries=9)
        self.refused("more than is allowed", ("./A.app/._y", b"apple"), max_bytes=8)
        self.refused("PackageInfo that is too large", PackageInfo=info("/Applications") + bytes(2000), max_info=1000)
        self.refused("table of contents", max_toc=100)
        self.refused("deeply nested", ("./A.app/a/b", b""), max_parts=4)
        links = (("./A.app/l", "x"), ("./A.app/m", "l"))
        self.refused("too long to resolve", *links, max_steps=2)  # one budget: each link alone needs at most 2
        self.refused("too many links", *links, max_targets=1)

    def run_script(self, data, answer="go\n", then=None):
        self.path.write_bytes(data)
        with subprocess.Popen([sys.executable, "-I", "-X", "utf8", str(SCRIPT), "pkg", str(self.path), str(self.out)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as run:
            first = run.stdout.readline()
            if then:
                self.path.write_bytes(then)
            _, errors = run.communicate(answer, timeout=30)
        return run.returncode, first, errors

    def test_the_script(self):
        data = package(("./A.app/l", "gone"))
        self.assertEqual(self.run_script(data, "no\n")[:2], (1, "8 A.app\n"))
        self.assertEqual(os.listdir(self.out), [])
        code, first, errors = self.run_script(data)
        self.assertEqual((code, first, errors), (0, "8 A.app\n", "Left out 1 link(s) that point to nothing.\n"))
        self.assertEqual(os.listdir(self.out / "Payload/A.app"), ["x"])
        code, _, errors = self.run_script(xar({"Payload": b""}))
        self.assertEqual((code, errors), (1, "The .pkg has a Payload without its PackageInfo.\n"))

    def test_an_unknown_encoding_is_refused_plainly(self):
        info = b'<?xml version="1.0" encoding="nope"?><pkg-info/>'
        code, _, errors = self.run_script(package(PackageInfo=info))
        self.assertEqual((code, errors), (1, "The .pkg is damaged or cannot be unpacked.\n"))

    def test_the_second_pass_holds_to_the_first(self):
        for fragment, load in (("more than is allowed", cpio(("./A.app/x", b"data" * 9))),
                               ("changed while", cpio(("./A.app/x", b""))),
                               ("exactly one app", cpio(("./B.app/x", b"data"))),
                               ("outside an app", cpio(("./x", b"data")))):
            with self.subTest(fragment=fragment):
                self.out = self.path.with_name(fragment)
                self.out.mkdir()
                code, _, errors = self.run_script(package(), then=package(load=load))
                self.assertEqual(code, 1)
                self.assertIn(fragment, errors)
                self.assertFalse((self.out / "Payload/B.app").exists())


if __name__ == "__main__":
    unittest.main()
