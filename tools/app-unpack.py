#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""app-unpack.py ipa|pkg FILE DEST: unpacks the one app of an .ipa, or of an already decrypted Mac .pkg, into
DEST/Payload. Every entry is vetted before anything is written. Of an .ipa, only what is below Payload/<name>.app/ is
read at all (iTunesMetadata.plist holds the Apple ID e-mail). Scripts of a .pkg are never read. Nothing is decrypted.
Prints "<bytes> <name>.app", waits for a line "go", then unpacks. A refusal goes to stderr."""
import os
import stat
import sys
import unicodedata
import zipfile
import zlib

MAX_ENTRIES = 500_000  # files and folders, the folders on the way of a name included
MAX_BYTES = 40 << 30
MAX_PATH_PARTS = 8_000_000  # parts of all paths together: bounds the time and memory that deep names take
MAX_NAME, MAX_PART = 1024, 255  # bytes of an entry name and of one part of it
FILE = object()  # a leaf of the tree of names


class Refused(Exception):
    pass


class Folder(dict):
    listed = False  # has an entry of its own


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
        """leaf is None for a folder's own entry, else what the name stands for."""
        self.parts_left -= len(parts)
        if self.parts_left < 0:
            raise Refused("The package has too many deeply nested names.")
        folder = self.root
        for end, part in enumerate(parts, 1):
            last = end == len(parts)
            key = unicodedata.normalize("NFD", part).casefold()
            if key not in folder:
                self.left -= 1
                if self.left < 0:
                    raise Refused("The package has too many entries.")
                if key == part:
                    key = part  # one string, not two
                folder[key] = (part, leaf if last and leaf is not None else Folder())
                node = folder[key][1]
            else:
                spelled, node = folder[key]
                if spelled != part or not isinstance(node, Folder) or (last and (leaf is not None or node.listed)):
                    raise Refused("The package has duplicate entry names.")
            if last and leaf is None:
                node.listed = True
            folder = node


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


UNPACK = {"ipa": unpack_ipa}


def main(kind, source, destination):
    try:
        return 0 if UNPACK[kind](source, destination) else 1
    except Refused as error:
        message = str(error)
    except OSError as error:
        message = f"Cannot unpack the .{kind}: {error.strerror or 'it is damaged'}."
    except (zipfile.BadZipFile, zlib.error, EOFError, NotImplementedError, RuntimeError, ValueError):
        message = f"The .{kind} is damaged or cannot be unpacked."
    print(message, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
