#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""app-unpack.py ipa|pkg FILE DEST: unpacks the one app of an .ipa, or of an already decrypted Mac .pkg, into
DEST/Payload. Every entry is vetted before anything is written. Of an .ipa, only what is below Payload/<name>.app/ is
read at all (iTunesMetadata.plist holds the Apple ID e-mail). Scripts of a .pkg are never read. Nothing is decrypted.
Prints "<bytes> <name>.app", waits for a line "go", then unpacks. A refusal goes to stderr."""
import lzma
import os
import re
import stat
import struct
import sys
import unicodedata
from xml.etree import ElementTree
from xml.parsers import expat
import zipfile
import zlib

MAX_ENTRIES = 500_000  # files and folders, the folders on the way of a name included
MAX_BYTES = 40 << 30
MAX_PATH_PARTS = 8_000_000  # parts of all paths together: bounds the time and memory that deep names take
MAX_NAME, MAX_PART = 1024, 255  # bytes of an entry name and of one part of it
MAX_TOC = 4 << 20  # table of contents of a .pkg, unpacked
XZ_MEMORY = 256 << 20
MAX_INFO = 1 << 20  # PackageInfo of a .pkg
MAX_HOPS = 40  # links followed while resolving one link
MAX_STEPS = 5_000_000  # path parts walked while resolving all links of a package
MAX_TARGETS = 16 << 20  # bytes of all link targets, which are kept until the end
CHUNK = 1 << 20
FILE = object()  # a leaf of the tree of names


class Refused(Exception):
    pass


class Folder(dict):
    __slots__ = ("parent", "name", "listed")  # listed: has an entry of its own

    def __init__(self, parent=None, name=""):
        super().__init__()
        self.parent, self.name, self.listed = parent, name, False

    def parts(self):
        """The path from the root, so that nothing has to keep it."""
        folder, parts = self, []
        while folder.parent is not None:
            parts.append(folder.name)
            folder = folder.parent
        return parts[::-1]


def check(parts):
    if len("/".join(parts).encode()) > MAX_NAME or any(len(p.encode()) > MAX_PART for p in parts):
        raise Refused("The package has an entry name that is too long.")
    if any(p in ("", ".", "..") or "/" in p or "\\" in p or any(unicodedata.category(c) == "Cc" for c in p)
           for p in parts):
        raise Refused("The package has an unsafe entry name.")


class Names:
    """The paths of a package, folder by folder: a filesystem that ignores case must see no two names as one."""

    def __init__(self, max_entries, max_parts=MAX_PATH_PARTS):
        self.root, self.left, self.parts_left = Folder(), max_entries, max_parts

    def add(self, parts, leaf):
        """leaf is None for a folder's own entry, else what the name stands for. Returns the folder it is in."""
        self.parts_left -= len(parts)
        if self.parts_left < 0:
            raise Refused("The package has too many deeply nested names.")
        folder = above = self.root
        for end, part in enumerate(parts, 1):
            last = end == len(parts)
            key = unicodedata.normalize("NFD", part).casefold()
            if key not in folder:
                self.left -= 1
                if self.left < 0:
                    raise Refused("The package has too many entries.")
                if key == part:
                    key = part  # one string, not two
                folder[key] = (part, leaf if last and leaf is not None else Folder(folder, part))
                node = folder[key][1]
            else:
                spelled, node = folder[key]
                if spelled != part or not isinstance(node, Folder) or (last and (leaf is not None or node.listed)):
                    raise Refused("The package has duplicate entry names.")
            if last and leaf is None:
                node.listed = True
            above, folder = folder, node
        return above


def make_folders(destination, parts):
    for part in parts:
        destination = os.path.join(destination, part)
        if not os.path.isdir(destination):
            os.mkdir(destination)
            os.chmod(destination, 0o755)
    return destination


def wait_for_go(total, app):
    print(total, app, flush=True)
    return sys.stdin.readline() == "go\n"


# .ipa


def vet(archive, max_entries=MAX_ENTRIES, max_bytes=MAX_BYTES, max_parts=MAX_PATH_PARTS):
    """(app folder name, total bytes, entries below it)."""
    names, apps, chosen, total = Names(max_entries, max_parts), set(), [], 0
    for info in archive.infolist():
        name = info.orig_filename  # filename is cut at a NUL
        parts = name.removesuffix("/").split("/")
        check(parts)
        if stat.S_IFMT(info.external_attr >> 16) not in (0, stat.S_IFREG, stat.S_IFDIR):
            raise Refused("The .ipa holds a link or another special file.")
        if info.flag_bits & 0x41:
            raise Refused("The .ipa has an encrypted zip entry.")
        if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
            raise Refused("The .ipa uses an unknown compression.")
        total += info.file_size
        names.add(parts, None if info.is_dir() else FILE)
        if len(parts) > 1 and parts[0] == "Payload" and parts[1].endswith(".app") and (len(parts) > 2 or info.is_dir()):
            apps.add(parts[1])
            chosen.append(info)
    if total > max_bytes:
        raise Refused("The .ipa unpacks to more than is allowed.")
    if len(apps) != 1:
        raise Refused("The .ipa must hold exactly one app in Payload.")
    return apps.pop(), total, chosen


def extract(archive, chosen, destination, max_bytes=MAX_BYTES):
    written = 0
    for info in chosen:
        parts = info.orig_filename.removesuffix("/").split("/")
        folder = make_folders(destination, parts if info.is_dir() else parts[:-1])
        if info.is_dir():
            continue
        with archive.open(info) as source, open(os.path.join(folder, parts[-1]), "xb") as target:
            while chunk := source.read(1 << 20):
                written += len(chunk)  # what is really written, whatever the entry declares
                if written > max_bytes:
                    raise Refused("The .ipa unpacks to more than is allowed.")
                target.write(chunk)
            os.fchmod(target.fileno(), 0o755 if info.external_attr >> 16 & 0o111 else 0o644)


def unpack_ipa(source, destination):
    with zipfile.ZipFile(source) as archive:
        app, total, chosen = vet(archive)
        if not wait_for_go(total, app):
            return False
        extract(archive, chosen, destination)
    return True


# .pkg: a XAR archive (big-endian header, zlib table of contents in XML, then the heap with the files)


def parse_xml(data):
    builder, parser = ElementTree.TreeBuilder(), expat.ParserCreate()

    def doctype(*_):
        raise Refused("The .pkg has a document type declaration.")

    parser.StartDoctypeDeclHandler = doctype  # no DTD, so no entities
    parser.StartElementHandler, parser.EndElementHandler = builder.start, builder.end
    parser.CharacterDataHandler = builder.data
    parser.Parse(data, True)
    return builder.close()


def number(element, tag):
    text = element.findtext(tag, "")
    if not re.fullmatch("[0-9]{1,18}", text):
        raise Refused("The .pkg is damaged: a size or position is not a number.")
    return int(text)


def xar_files(source, max_toc=MAX_TOC, max_entries=MAX_ENTRIES):
    """{path parts: (start, length, encoding) of a file's data, or None}."""
    header = source.read(28)
    if len(header) < 28 or header[:4] != b"xar!":
        raise Refused("The .pkg is not a XAR archive.")
    _, header_size, version, packed, unpacked, _ = struct.unpack(">4sHHQQI", header)
    if version != 1:
        raise Refused("The .pkg is a XAR archive of an unknown version.")
    if max(packed, unpacked) > max_toc:
        raise Refused("The .pkg has a table of contents that is too large.")
    heap, end = header_size + packed, os.fstat(source.fileno()).st_size
    if heap > end:
        raise Refused("The .pkg is damaged: it is cut off.")
    source.seek(header_size)
    inflater = zlib.decompressobj()
    text = inflater.decompress(source.read(packed), max_toc + 1)
    if len(text) > max_toc:
        raise Refused("The .pkg has a table of contents that is too large.")
    if not inflater.eof:
        raise Refused("The .pkg is damaged: its table of contents is cut off.")
    toc = parse_xml(text).find("toc")
    if toc is None:
        raise Refused("The .pkg is damaged: it has no table of contents.")
    names, files, ranges, folders = Names(max_entries), {}, [], [(toc, ())]
    while folders:
        element, above = folders.pop()
        for item in element.findall("file"):
            label = item.find("name")
            if label is None or label.get("enctype") or not label.text:
                raise Refused("The .pkg has an unsafe entry name.")
            parts = above + (label.text,)
            check(parts)
            kind = item.findtext("type")
            if kind not in ("file", "directory"):
                raise Refused("The .pkg holds a link or another special file.")
            names.add(parts, None if kind == "directory" else FILE)
            if kind == "directory":
                folders.append((item, parts))
                continue
            data, files[parts] = item.find("data"), None
            if data is None:
                continue
            offset, length = number(data, "offset"), number(data, "length")
            if heap + offset + length > end:
                raise Refused("The .pkg has a file outside the archive.")
            if length:
                ranges.append((offset, length))
            encoding = data.find("encoding")
            style = "application/octet-stream" if encoding is None else encoding.get("style")
            files[parts] = (heap + offset, length, style)
    ranges.sort()
    if any(start + length > after for (start, length), (after, _) in zip(ranges, ranges[1:])):
        raise Refused("The .pkg has files that overlap.")
    return files


def components(files):
    """The folders that hold a Payload: the top of a component package, the .pkg folders of a product archive."""
    found = [parts[:-1] for parts in files if parts[-1] == "Payload"
             and (len(parts) == 1 or (len(parts) == 2 and parts[0].endswith(".pkg")))]
    if any(where + ("PackageInfo",) not in files for where in found):
        raise Refused("The .pkg has a Payload without its PackageInfo.")
    return found


def read_range(source, start, length):
    while length:
        source.seek(start)
        chunk = source.read(min(length, CHUNK))
        if not chunk:
            raise Refused("The .pkg is damaged: it is cut off.")
        start, length = start + len(chunk), length - len(chunk)
        yield chunk


def inflate(chunks, wbits):
    inflater = zlib.decompressobj(wbits)
    for chunk in chunks:
        while True:
            out = inflater.decompress(chunk, CHUNK)  # never more than CHUNK at once
            yield out
            chunk = inflater.unconsumed_tail
            if inflater.eof:
                return
            if not chunk and len(out) < CHUNK:
                break
    raise Refused("The .pkg is damaged: compressed data is cut off.")


def content(source, entry):
    """The bytes of a file of the archive, piece by piece."""
    if entry is None:
        return iter(())
    start, length, style = entry
    chunks = read_range(source, start, length)
    if style == "application/octet-stream":
        return chunks
    if style == "application/x-gzip":  # in XAR this names a zlib stream
        return inflate(chunks, zlib.MAX_WBITS)
    raise Refused("The .pkg uses an unknown compression.")


class Stream:
    def __init__(self, chunks):
        self.chunks, self.buffer = iter(chunks), bytearray()

    def read(self, size):
        """size bytes, fewer only at the end."""
        while len(self.buffer) < size and (chunk := next(self.chunks, None)) is not None:
            self.buffer += chunk
        data = bytes(self.buffer[:size])
        del self.buffer[:size]
        return data

    def pieces(self, size):
        """Exactly size bytes, piece by piece."""
        while size:
            data = self.read(min(size, CHUNK))
            if not data:
                raise Refused("The .pkg is damaged: its payload is cut off.")
            size -= len(data)
            yield data

    def exactly(self, size):
        return b"".join(self.pieces(size))

    def rest(self):
        while data := self.read(CHUNK):
            yield data


def unpbzx(stream, memory):
    """After "pbzx" and a chunk size: chunks of (unpacked size, stored size, data), each xz or, if the sizes are
    equal, not compressed."""
    stream.exactly(8)
    while head := stream.read(16):
        if len(head) != 16:
            raise Refused("The .pkg is damaged: its payload is cut off.")
        size, length = struct.unpack(">QQ", head)
        if size == length:
            yield from stream.pieces(length)
            continue
        unpacker = lzma.LZMADecompressor(lzma.FORMAT_XZ, memlimit=memory)
        try:
            for piece in stream.pieces(length):
                out = unpacker.decompress(piece, CHUNK)
                while True:
                    size -= len(out)
                    if size < 0:
                        raise Refused("The .pkg is damaged: a chunk is longer than it says.")
                    yield out
                    if unpacker.eof or unpacker.needs_input:
                        break
                    out = unpacker.decompress(b"", CHUNK)
        except lzma.LZMAError:
            raise Refused("The .pkg has a chunk that is damaged or needs too much memory.") from None
        if size or not unpacker.eof or unpacker.unused_data:
            raise Refused("The .pkg is damaged: a chunk is not as long as it says.")


def payload(chunks, memory=XZ_MEMORY):
    """The cpio archive inside a Payload."""
    stream = Stream(chunks)
    magic = stream.read(4)
    if magic[:2] == b"\x1f\x8b":
        stream.buffer[:0] = magic
        yield from inflate(stream.rest(), 16 + zlib.MAX_WBITS)
    elif magic == b"pbzx":
        yield from unpbzx(stream, memory)
    else:
        raise Refused("The .pkg uses an unknown compression.")


# .pkg: PackageInfo and the cpio archive in odc format


class Link:
    def __init__(self, target):
        self.target = target


def location(chunks, max_info):
    """The folder a component is installed in, as path parts."""
    data = bytearray()
    for chunk in chunks:
        data += chunk
        if len(data) > max_info:
            raise Refused("The .pkg has a PackageInfo that is too large.")
    info = parse_xml(bytes(data))
    where = info.get("install-location", "/")
    if info.tag != "pkg-info" or not where.startswith("/"):
        raise Refused("The .pkg has a PackageInfo without a usable install-location.")
    return [part for part in where.split("/") if part]  # checked with every path it is joined to


def cpio(stream):
    """(name, mode, size) of each entry. The size bytes must be taken from the stream before the next one."""
    while True:
        header = stream.exactly(76)
        if not re.fullmatch(rb"070707[0-7]{70}", header):
            raise Refused("The .pkg uses an unknown archive format.")
        mode, length, size = (int(header[a:b], 8) for a, b in ((18, 24), (59, 65), (65, 76)))
        raw = stream.exactly(length)
        try:
            name = raw.removesuffix(b"\0").decode()
        except UnicodeDecodeError:
            raise Refused("The .pkg has an entry name that is not UTF-8.") from None
        if not raw.endswith(b"\0"):
            raise Refused("The .pkg is damaged: an entry name does not end.")
        if name == "TRAILER!!!":
            return
        yield name, mode, size


def resolves(folder, target, steps):
    """The target of a link in folder, spelled as the names it leads through are, or None if it leads to nothing. A way
    out of the app, or round in a loop, is refused. steps is the one-item budget that all links of a package share."""
    own, pending, hops = target.split("/"), [], 0

    def follow(parts, places):
        steps[0] -= len(parts)  # charged when queued, so that splitting is paid for too
        if steps[0] < 0:
            raise Refused("The .pkg has links that take too long to resolve.")
        pending.extend(reversed(list(zip(parts, places))))

    follow(own, range(len(own)))
    while pending:
        part, place = pending.pop()
        if part in ("", "."):
            continue
        if part == "..":
            if folder.parent.parent is None:  # the top of the app
                raise Refused("The .pkg has a link that leaves the app.")
            folder = folder.parent
            continue
        wanted = unicodedata.normalize("NFD", part)
        spelled, node = folder.get(wanted.casefold(), (None, None))
        if spelled is None or unicodedata.normalize("NFD", spelled) != wanted:  # NFC and NFD match, case does not
            return None
        if place is not None:
            own[place] = spelled
        if isinstance(node, Link):
            hops += 1
            if hops > MAX_HOPS:
                raise Refused("The .pkg has links that go round in a loop.")
            parts = node.target.split("/")
            follow(parts, [None] * len(parts))
        elif isinstance(node, Folder):
            folder = node
        elif pending:
            return None
    return "/".join(own)


def walk(path, destination=None, app=None, max_entries=MAX_ENTRIES, max_bytes=MAX_BYTES, max_info=MAX_INFO,
         max_toc=MAX_TOC, memory=XZ_MEMORY, max_parts=MAX_PATH_PARTS, max_steps=MAX_STEPS, max_targets=MAX_TARGETS):
    """Reads every payload and vets each entry; writes them below destination/Payload if one is given.
    Returns (app folder name, total bytes, number of links that point to nothing)."""
    names, apps, links, total, count = Names(max_entries, max_parts), {app} - {None}, [], 0, 0
    targets = 0
    out = destination and make_folders(destination, ["Payload"])
    with open(path, "rb") as source:
        files = xar_files(source, max_toc, max_entries)
        for where in components(files):
            base = location(content(source, files[where + ("PackageInfo",)]), max_info)
            stream = Stream(payload(content(source, files[where + ("Payload",)]), memory))
            for name, mode, size in cpio(stream):
                total, count = total + size, count + 1
                if count > max_entries:
                    raise Refused("The .pkg has too many entries.")
                if total > max_bytes:
                    raise Refused("The .pkg unpacks to more than is allowed.")
                kind = stat.S_IFMT(mode)
                if kind == stat.S_IFDIR:
                    name = name.removesuffix("/")
                parts = [] if name == "." else name.removeprefix("./").split("/")
                full = base + parts
                icon = kind == stat.S_IFREG and full[-1:] == ["Icon\r"]  # macOS: a folder's own icon
                check(full[:-1] if icon else full)
                if kind not in (stat.S_IFDIR, stat.S_IFREG, stat.S_IFLNK):
                    raise Refused("The .pkg holds a device or another special file.")
                data = stream.pieces(size)
                if icon or (kind == stat.S_IFREG and full and full[-1].startswith("._")):  # and AppleDouble
                    pass
                elif len(full) < 2 and kind == stat.S_IFDIR and full in ([], ["Applications"]):
                    pass
                elif (len(full) < 2 or full[0] != "Applications" or not full[1].endswith(".app")
                      or (len(full) == 2 and kind != stat.S_IFDIR)):
                    raise Refused("The .pkg holds files outside an app in /Applications.")
                else:
                    apps.add(full[1])
                    if len(apps) > 1:
                        raise Refused("The .pkg must hold exactly one app.")
                    inside = full[1:]
                    if kind == stat.S_IFDIR:
                        names.add(inside, None)
                        if out:
                            make_folders(out, inside)
                    elif kind == stat.S_IFREG:
                        names.add(inside, FILE)
                        if out:
                            with open(os.path.join(make_folders(out, inside[:-1]), inside[-1]), "xb") as target:
                                for chunk in data:
                                    target.write(chunk)
                                os.fchmod(target.fileno(), 0o755 if mode & 0o111 else 0o644)
                    else:
                        targets += size
                        if size > MAX_NAME:
                            raise Refused("The .pkg has a link that is too long.")
                        if targets > max_targets:
                            raise Refused("The .pkg has too many links.")
                        to = b"".join(data).decode()
                        if not to or to.startswith("/") or any(unicodedata.category(c) == "Cc" for c in to):
                            raise Refused("The .pkg has a link that leaves the app.")
                        link = Link(to)
                        links.append((names.add(inside, link), inside[-1], link))
                for _ in data:  # what was not written
                    pass
    if len(apps) != 1:
        raise Refused("The .pkg must hold exactly one app.")
    # Only now is every name known. Making the links after all files is a second barrier against writing through one:
    # the first is that Names refuses anything below a link.
    steps = [max_steps]
    found = [resolves(folder, link.target, steps) for folder, _, link in links]
    if out:
        for (folder, name, _), target in zip(links, found):
            place = make_folders(out, folder.parts())
            if target is not None:
                os.symlink(target, os.path.join(place, name))
    return apps.pop(), total, found.count(None)


def unpack_pkg(source, destination):
    app, total, dropped = walk(source)
    if not wait_for_go(total, app):
        return False
    # The same rules again, held to what was announced.
    if walk(source, destination, app, max_bytes=total)[1] != total:
        raise Refused("The .pkg changed while it was read.")
    if dropped:
        print(f"Left out {dropped} link(s) that point to nothing.", file=sys.stderr)
    return True


UNPACK = {"ipa": unpack_ipa, "pkg": unpack_pkg}


def main(kind, source, destination):
    try:
        return 0 if UNPACK[kind](source, destination) else 1
    except Refused as error:
        message = str(error)
    except OSError as error:
        message = f"Cannot unpack the .{kind}: {error.strerror or 'it is damaged'}."
    except (zipfile.BadZipFile, zlib.error, expat.ExpatError, EOFError, NotImplementedError, RuntimeError, ValueError,
            LookupError, MemoryError):
        message = f"The .{kind} is damaged or cannot be unpacked."
    print(message, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
