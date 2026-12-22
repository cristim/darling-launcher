"""Small Mach-O images and nightly trees for the tests."""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "tools"))
ARM64 = 0x0100000C


def _text(name):
    raw = name.encode() + b"\0"
    return raw + b"\0" * (-len(raw) % 8)


def _dylib(cmd, name, compat=0):
    raw = _text(name)
    return struct.pack("<IIIIII", cmd, 24 + len(raw), 24, 0, 0, compat) + raw


def _node(names):
    """A one-level export trie."""
    edges = [n.encode() + b"\0" for n in names]
    start = 2 + sum(len(e) + 2 for e in edges)
    out = bytearray([0, len(edges)])
    for index, edge in enumerate(edges):
        offset = start + 3 * index
        out += edge + bytes([offset & 0x7F | 0x80, offset >> 7])
    return bytes(out) + b"\x01\x00\x00" * len(edges)


def macho(install, loads=(), reexports=(), exports=(), subtype=0, cputype=ARM64, rpaths=(), compat=0, filetype=6,
          dyld_info=False):
    commands = [_dylib(0xD, install, compat)]
    commands += [struct.pack("<III", 0x8000001C, 12 + len(_text(p)), 12) + _text(p) for p in rpaths]
    commands += [_dylib(0xC, n) for n in loads] + [_dylib(0x8000001F, n) for n in reexports]
    trie = _node(exports)
    size = sum(map(len, commands)) + 16
    if dyld_info:
        size += 32
        commands.append(struct.pack("<12I", 0x80000022, 48, *[0] * 8, 32 + size, len(trie)))
    else:
        commands.append(struct.pack("<IIII", 0x80000033, 16, 32 + size, len(trie)))
    header = struct.pack("<IIIIIIII", 0xFEEDFACF, cputype, subtype, filetype, len(commands), size, 0, 0)
    return header + b"".join(commands) + trie


def put(path, data=b""):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as stream:
        stream.write(data.encode() if isinstance(data, str) else data)
    return path


def nightly_file(nightly, guest, data):
    return put(os.path.join(nightly, "opt/darling/libexec/darling") + guest, data)
