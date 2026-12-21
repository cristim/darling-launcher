# SPDX-License-Identifier: GPL-3.0-or-later
"""Host path checks, the host-to-guest translation and the inspection of framework override directories."""
import mmap
import os

GUEST_ROOT = "/Volumes/SystemRoot"
MAX_OVERRIDE_ENTRIES = 20000
RESOURCE_PLACES = ("Resources", "Versions/Current/Resources", "Versions/C/Resources", "Versions/A/Resources")


# These may also name directories of the guest system itself, which are passed through untranslated.
FALLBACK_NAMES = ("DYLD_FALLBACK_FRAMEWORK_PATH", "DYLD_FALLBACK_LIBRARY_PATH")
GUEST_SYSTEM = ("/System/Library/", "/Library/Frameworks/", "/usr/lib/", "/usr/local/lib/")
# Messages only the two shutdowns scoped to one container have; older launchers signal every darlingserver and mldr.
SCOPED_SHUTDOWN_MARKERS = (b"Container shutdown incomplete; refusing broader cleanup.",
                           b"Incomplete Darling descendant list during shutdown")


def is_guest_path(value):
    return value.startswith("/") and os.path.normpath(value) == value and (value + "/").startswith(GUEST_SYSTEM)


def guest_path(host):
    host = os.fspath(host)
    if not os.path.isabs(host):
        raise ValueError(f"not an absolute host path: {host!r}")
    return GUEST_ROOT + host


def host_and_guest(value, guest_ok=False):
    """Both forms of a host path, or of a colon-separated list of them. guest_ok keeps guest system paths as they are."""
    return {"host": value, "guest": ":".join(part if guest_ok and is_guest_path(part) else guest_path(part)
                                             for part in value.split(":"))}


def shutdown_is_scoped(darling):
    try:
        with open(darling, "rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as content:
            return any(content.find(marker) >= 0 for marker in SCOPED_SHUTDOWN_MARKERS)
    except (OSError, ValueError):
        return False


def resolve_within(value, roots):
    """The realpath of an existing absolute host path that lies at or below one of roots, else None.
    Escaping symlinks resolve outside the roots and are therefore refused."""
    if not value.startswith("/") or any(part in (".", "..") for part in value.split("/")):
        return None
    try:
        real = os.path.realpath(value, strict=True)
    except (OSError, ValueError):
        return None
    for root in roots:
        base = os.path.realpath(root)
        if real == base or real.startswith(base.rstrip("/") + "/"):
            return real
    return None


def inspect_frameworks(directory):
    """Returns (overrides, invalid_reason) for one prepended framework directory. A dangling symlink inside it makes
    the dynamic loader silently use a different file, so the arm must not run."""
    seen = 0

    def fail(error):
        raise error

    try:
        for current, directories, files in os.walk(directory, onerror=fail):
            for name in directories + files:
                seen += 1
                path = os.path.join(current, name)
                if os.path.islink(path) and not os.path.exists(path):
                    return [], f"dangling symlink {path}"
            if seen > MAX_OVERRIDE_ENTRIES:
                return [], f"{directory} has more than {MAX_OVERRIDE_ENTRIES} entries, too many to check"
        names = sorted(n for n in os.listdir(directory) if n.endswith(".framework"))
    except OSError as error:
        return [], f"cannot inspect {error.filename}: {error.strerror}"
    overrides = []
    for name in names:
        path = os.path.join(directory, name)
        overrides.append({"path": path, "resources": any(os.path.isdir(os.path.join(path, p)) for p in RESOURCE_PLACES)})
    return overrides, None
