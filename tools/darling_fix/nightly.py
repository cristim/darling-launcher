# SPDX-License-Identifier: GPL-3.0-or-later
"""Guest paths inside an unpacked nightly."""
import os
import posixpath

GUEST_PREFIX = "opt/darling/libexec/darling"


def root(nightly):
    return os.path.join(os.path.realpath(nightly), GUEST_PREFIX)


def resolve(nightly, guest):
    """The canonical guest path of an existing file, following symlinks as the guest would, else None."""
    base = root(nightly)
    pending, done, links = [p for p in guest.split("/") if p], [], 0
    while pending:
        part = pending.pop(0)
        if part == ".":
            continue
        if part == "..":
            if done:
                done.pop()
            continue
        path = os.path.join(base, *done, part)
        if not os.path.islink(path):
            done.append(part)
            continue
        links += 1
        if links > 32:
            return None
        target = os.readlink(path)
        if posixpath.isabs(target):
            done = []
        pending = [p for p in target.split("/") if p] + pending
    return "/" + "/".join(done) if os.path.isfile(os.path.join(base, *done)) else None


def host(nightly, guest):
    canonical = resolve(nightly, guest)
    return root(nightly) + canonical if canonical else None
