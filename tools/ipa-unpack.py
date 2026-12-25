#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ipa-unpack.py IPA DEST: unpacks the one app of an .ipa into DEST/Payload. Every entry is vetted before anything is
written, and only what is below Payload/<name>.app/ is read at all (iTunesMetadata.plist holds the Apple ID e-mail).
Prints "<bytes> <name>.app", waits for a line "go", then unpacks. A refusal goes to stderr."""
import os
import stat
import sys
import unicodedata
import zipfile
import zlib

MAX_ENTRIES = 100_000
MAX_BYTES = 8 << 30
MAX_NAME, MAX_PART = 1024, 255  # bytes of an entry name and of one part of it
MAX_SPELLED = 128 << 20  # characters of all names with the folders on their way: bounds the time and memory of vetting


class Refused(Exception):
    pass


def vet(archive, max_entries=MAX_ENTRIES, max_bytes=MAX_BYTES):
    """(app folder name, total bytes, [(entry, path parts)] below it)."""
    infos = archive.infolist()
    if len(infos) > max_entries:
        raise Refused("The .ipa has too many entries.")
    names, spellings, apps, chosen, total = set(), {}, set(), [], 0
    spelled_total = 0
    for info in infos:
        name = info.orig_filename  # filename is cut at a NUL
        if len(name.encode()) > MAX_NAME or any(len(p.encode()) > MAX_PART for p in name.split("/")):
            raise Refused("The .ipa has an entry name that is too long.")
        parts = name.removesuffix("/").split("/")
        if "\\" in name or any(unicodedata.category(c) == "Cc" for c in name) or any(p in ("", ".", "..") for p in parts):
            raise Refused("The .ipa has an unsafe entry name.")
        if stat.S_IFMT(info.external_attr >> 16) not in (0, stat.S_IFREG, stat.S_IFDIR):
            raise Refused("The .ipa holds a link or another special file.")
        if info.flag_bits & 0x41:
            raise Refused("The .ipa has an encrypted zip entry.")
        if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
            raise Refused("The .ipa uses an unknown compression.")
        total += info.file_size
        # A filesystem that ignores case must see no two names as one: neither entries nor the folders on their way.
        for end in range(1, len(parts) + 1):
            spelled = "/".join(parts[:end])
            spelled_total += len(spelled)
            if spelled_total > MAX_SPELLED:
                raise Refused("The .ipa has too many deeply nested names.")
            key = unicodedata.normalize("NFD", spelled).casefold()
            folder = end < len(parts) or info.is_dir()
            if spellings.setdefault(key, (spelled, folder)) != (spelled, folder) or (end == len(parts) and key in names):
                raise Refused("The .ipa has duplicate entry names.")
        names.add(key)
        if len(parts) > 1 and parts[0] == "Payload" and parts[1].endswith(".app") and (len(parts) > 2 or info.is_dir()):
            apps.add(parts[1])
            chosen.append((info, parts))
    if total > max_bytes:
        raise Refused("The .ipa unpacks to more than is allowed.")
    if len(apps) != 1:
        raise Refused("The .ipa must hold exactly one app in Payload.")
    return apps.pop(), total, chosen


def extract(archive, chosen, destination, max_bytes=MAX_BYTES):
    written = 0
    for info, parts in chosen:
        folder = destination
        for part in parts if info.is_dir() else parts[:-1]:
            folder = os.path.join(folder, part)
            if not os.path.isdir(folder):
                os.mkdir(folder)
                os.chmod(folder, 0o755)
        if info.is_dir():
            continue
        with archive.open(info) as source, open(os.path.join(folder, parts[-1]), "xb") as target:
            while chunk := source.read(1 << 20):
                written += len(chunk)  # what is really written, whatever the entry declares
                if written > max_bytes:
                    raise Refused("The .ipa unpacks to more than is allowed.")
                target.write(chunk)
            os.fchmod(target.fileno(), 0o755 if info.external_attr >> 16 & 0o111 else 0o644)


def main(ipa, destination):
    try:
        with zipfile.ZipFile(ipa) as archive:
            app, total, chosen = vet(archive)
            print(total, app, flush=True)
            if sys.stdin.readline() != "go\n":
                return 1
            extract(archive, chosen, destination)
        return 0
    except Refused as error:
        message = str(error)
    except OSError as error:
        message = f"Cannot unpack the .ipa: {error.strerror or 'it is damaged'}."
    except (zipfile.BadZipFile, zlib.error, EOFError, NotImplementedError, RuntimeError, ValueError):
        message = "The .ipa is damaged or cannot be unpacked."
    print(message, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
