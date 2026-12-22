# SPDX-License-Identifier: GPL-3.0-or-later
"""Put a rebuilt image into an override directory. Only out/work is writable by sandboxed steps, so the
override is made beside it, by us, and the signed file is copied in."""
import filecmp
import os
import shutil
import stat
import tempfile

from . import FixError, macho, nightly, run


def copy_out(path, destination):
    """Copies a file that a sandboxed step produced, without following a link and only if it is regular."""
    if os.path.realpath(os.path.dirname(path)) != os.path.dirname(path):
        raise FixError(f"refused {path}: a directory on the way to it is a link")
    try:
        source = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as error:
        raise FixError(f"there is no regular file {path}: {error.strerror}")
    with os.fdopen(source, "rb") as stream:
        info = os.fstat(source)
        if not stat.S_ISREG(info.st_mode) or info.st_size > macho.MAX_FILE:
            raise FixError(f"there is no regular file of a usable size at {path}")
        target = os.open(destination, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o755)
        with os.fdopen(target, "wb") as copy:
            shutil.copyfileobj(stream, copy)


def _refuse_shared_leaf(nightly_dir, image):
    """DYLD_LIBRARY_PATH matches by file name alone, so an override must not capture a different library."""
    base, leaf = nightly.root(nightly_dir), image.rsplit("/", 1)[1]
    for current, directories, files in os.walk(base):
        if leaf not in files and leaf not in directories:
            continue
        guest = os.path.join(current, leaf)[len(base):]
        found = nightly.resolve(nightly_dir, guest)
        if found and found != image and not filecmp.cmp(base + found, base + image, shallow=False):
            raise FixError(f"cannot stage {image}: the override would also replace {guest}")


def _sign(built, leaf, work, adhoc_sign, sandbox, timeout):
    """The path of a signed copy of built, made inside the sandbox."""
    directory = tempfile.mkdtemp(dir=work)
    unsigned = os.path.join(directory, leaf)
    copy_out(built, unsigned)
    run.run([adhoc_sign, f"--identifier={leaf}", unsigned], directory, os.path.join(work, "tmp"), sandbox, timeout)
    return unsigned


def stage(nightly_dir, image, built, out, adhoc_sign, sandbox=(), timeout=600):
    """(directory to prepend, the variable to prepend it to, the staged binary). image is canonical, built
    is outside out/work. A failure leaves no override directory."""
    parts = image.split("/")
    frameworks = [i for i, part in enumerate(parts) if part.endswith(".framework")]
    # dyld looks in DYLD_FRAMEWORK_PATH only for a framework's own binary, not for dylibs inside one
    end = frameworks[-1] + 1 if frameworks and parts[frameworks[-1]] == parts[-1] + ".framework" else None
    if end is None:
        _refuse_shared_leaf(nightly_dir, image)
    signed = _sign(built, parts[-1], os.path.join(out, "work"), adhoc_sign, sandbox, timeout)
    directory = os.path.join(out, "override")
    try:
        os.mkdir(directory)
    except FileExistsError:
        raise FixError(f"refused: {directory} already exists")
    try:
        if end is None:
            binary, variable = os.path.join(directory, parts[-1]), "DYLD_LIBRARY_PATH"
        else:
            copy = os.path.join(directory, parts[end - 1])
            shutil.copytree(nightly.root(nightly_dir) + "/".join(parts[:end]), copy, symlinks=True)
            for current, directories, files in os.walk(copy):
                for name in directories + files:
                    path = os.path.join(current, name)
                    if os.path.islink(path) and (
                            os.path.isabs(os.readlink(path)) or not os.path.exists(path)
                            or not os.path.realpath(path).startswith(os.path.realpath(copy) + "/")):
                        raise FixError(f"cannot stage {parts[end - 1]}: the link {path[len(copy) + 1:]} leaves it")
            binary, variable = os.path.join(copy, *parts[end:]), "DYLD_FRAMEWORK_PATH"
            os.unlink(binary)
        copy_out(signed, binary)
    except BaseException:
        shutil.rmtree(directory)
        raise
    return directory, variable, binary
