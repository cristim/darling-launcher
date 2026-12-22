# SPDX-License-Identifier: GPL-3.0-or-later
"""A bounded reader for the parts of a Mach-O image that the comparison needs. The input is untrusted."""
import os
import struct
from dataclasses import dataclass

from . import FixError

MAX_FILE = 1 << 29
# all symbol names together, so that a small file cannot expand into gigabytes
MAX_NAME_BYTES = 1 << 26
MAX_COMMANDS = 10000
MAX_SYMBOLS = 2_000_000
CPU_ARM64, ARM64E = 0x0100000C, 2
_LOADS = (0xC, 0x80000018, 0x20, 0x80000023)
_ID, _REEXPORT, _SYMTAB, _RPATH = 0xD, 0x8000001F, 0x2, 0x8000001C
_DYLD_INFO, _EXPORTS_TRIE = (0x22, 0x80000022), 0x80000033
_BIG_ENDIAN = (b"\xfe\xed\xfa\xce", b"\xfe\xed\xfa\xcf")


@dataclass(frozen=True)
class Image:
    cputype: int
    cpusubtype: int
    filetype: int
    install_name: str
    loads: frozenset
    reexports: tuple
    exports: frozenset
    rpaths: frozenset
    compat_version: int

    @property
    def arm64e(self):
        return self.cputype == CPU_ARM64 and self.cpusubtype == ARM64E


def _take(data, offset, size):
    if offset < 0 or size < 0 or offset + size > len(data):
        raise FixError("malformed Mach-O: a field points outside the file")
    return data[offset:offset + size]


def _unpack(fmt, data, offset):
    return struct.unpack(fmt, _take(data, offset, struct.calcsize(fmt)))


def _string(data, offset):
    end = data.find(b"\0", offset) if 0 <= offset < len(data) else -1
    if end < 0:
        raise FixError("malformed Mach-O: unterminated string")
    return data[offset:end].decode("utf-8", "surrogateescape")


def _uleb(data, offset):
    value = 0
    for shift in range(0, 64, 7):
        byte = _take(data, offset, 1)[0]
        offset += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, offset
    raise FixError("malformed Mach-O: number too long")


def _trie(data):
    names, stack, seen, total = set(), [(0, b"")], set(), 0
    while stack:
        node, prefix = stack.pop()
        if node in seen:
            raise FixError("malformed Mach-O: the export trie loops")
        seen.add(node)
        size, offset = _uleb(data, node)
        if size:
            names.add(prefix.decode("utf-8", "surrogateescape"))
        offset += size
        count = _take(data, offset, 1)[0]
        offset += 1
        for _ in range(count):
            label = _string(data, offset).encode("utf-8", "surrogateescape")
            child, offset = _uleb(data, offset + len(label) + 1)
            total += len(prefix) + len(label)
            if total > MAX_NAME_BYTES:
                raise FixError("malformed Mach-O: symbol names are too large")
            stack.append((child, prefix + label))
    return names


def _symbols(data, wide, symoff, count, stroff, strsize):
    if count > MAX_SYMBOLS:
        raise FixError("malformed Mach-O: too many symbols")
    strings, names, total = _take(data, stroff, strsize), set(), 0
    for index in range(count):
        strx, kind = _unpack("<IB", data, symoff + index * (16 if wide else 12))
        # external, not private, not a debug entry, not undefined
        if kind & 0x01 and not kind & 0xF0 and kind & 0x0E:
            name = _string(strings, strx)
            total += len(name)
            if total > MAX_NAME_BYTES:
                raise FixError("malformed Mach-O: symbol names are too large")
            names.add(name)
    return names


def _thin(data):
    magic = _take(data, 0, 4)
    if magic not in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
        raise FixError("not a little-endian Mach-O image")
    wide = magic[0] == 0xCF
    cputype, cpusubtype, filetype, ncmds, sizeofcmds = _unpack("<IIIII", data, 4)
    offset = 32 if wide else 28
    _take(data, offset, sizeofcmds)
    if ncmds > MAX_COMMANDS:
        raise FixError("malformed Mach-O: too many load commands")
    end = offset + sizeofcmds
    install_name, loads, reexports, symtab, trie = "", set(), [], None, None
    rpaths, compat = set(), 0
    for _ in range(ncmds):
        cmd, size = _unpack("<II", data, offset)
        if size < 8 or offset + size > end:
            raise FixError("malformed Mach-O: bad load command size")
        body = data[offset:offset + size]
        if cmd in (_ID, _REEXPORT, *_LOADS):
            name = _string(body, _unpack("<I", body, 8)[0])
            if cmd == _ID:
                install_name, compat = name, _unpack("<I", body, 20)[0]
            elif cmd == _REEXPORT:
                reexports.append(name)
            else:
                loads.add(name)
        elif cmd == _RPATH:
            rpaths.add(_string(body, _unpack("<I", body, 8)[0]))
        elif cmd == _SYMTAB:
            symtab = _unpack("<IIII", body, 8)
        elif cmd in _DYLD_INFO:
            trie = _unpack("<II", body, 40)
        elif cmd == _EXPORTS_TRIE:
            trie = _unpack("<II", body, 8)
        offset += size
    if trie and trie[1]:
        exports = _trie(_take(data, *trie))
    else:
        exports = _symbols(data, wide, *symtab) if symtab else set()
    return Image(cputype, cpusubtype & 0x00FFFFFF, filetype, install_name, frozenset(loads), tuple(reexports),
                 frozenset(exports), frozenset(rpaths), compat)


def read(path):
    """The list of images in a thin or universal file."""
    try:
        if os.path.getsize(path) > MAX_FILE:
            raise FixError(f"{path} is too large to parse")
        with open(path, "rb") as stream:
            data = stream.read(MAX_FILE)
    except OSError as error:
        raise FixError(f"cannot read {path}: {error.strerror}")
    if data[:4] not in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        return [_thin(data)]
    wide = data[3] == 0xBF
    count = _unpack(">I", data, 4)[0]
    if not 0 < count <= 16:
        raise FixError("malformed universal Mach-O")
    images = []
    for index in range(count):
        entry = 8 + index * (32 if wide else 20)
        offset, size = _unpack(">QQ" if wide else ">II", data, entry + 8)
        image = _take(data, offset, size)
        # PowerPC slices, which nothing here rebuilds or loads
        if image[:4] not in _BIG_ENDIAN:
            images.append(_thin(image))
    return images
