# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a library twice, from the unedited source and with a patch, for one exact patch and commit.

git runs only in a repository made here, which borrows the objects of the launcher's clean clone: no file, setting
or hook of the component tree or of the clone takes part."""
import contextlib
import fcntl
import glob
import hashlib
import os
import re
import stat
import subprocess

from . import FixError, build, mapping

_ID = re.compile(r"[0-9a-f]{40}")
_FILES = ("100644", "100755")


def _blob_id(data):
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


class _Scratch:
    def __init__(self, clone, directory):
        objects = os.path.join(os.path.realpath(clone), ".git", "objects")
        if not os.path.isdir(objects) or "\n" in objects:
            raise FixError(f"{clone} is not a git clone")
        self.git_dir = os.path.join(directory, "repo")
        self.home = directory
        self.git("init", "-q", "--bare", "--template=", self.git_dir)
        with open(os.path.join(self.git_dir, "objects/info/alternates"), "w", encoding="utf-8") as stream:
            stream.write(objects + "\n")

    def git(self, *args):
        env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "HOME": self.home, "GIT_CONFIG_NOSYSTEM": "1",
               "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_DIR": self.git_dir, "GIT_NO_REPLACE_OBJECTS": "1"}
        settings = ("core.hooksPath=/dev/null", "core.attributesFile=/dev/null")
        done = subprocess.run(["git", *(part for s in settings for part in ("-c", s)), *args], cwd=self.home, env=env,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600)
        if done.returncode:
            raise FixError(f"git {args[0]} failed: {done.stderr.decode('utf-8', 'replace').strip()[-2000:]}")
        return done.stdout


def _checkout(source, repository):
    if repository == mapping.SUPERPROJECT:
        return source
    found = [path for path, url in mapping.submodules(source).items() if mapping._repository(url) == repository]
    if len(found) != 1:
        raise FixError(f"{repository} is checked out {len(found)} times in the component tree, not once")
    return os.path.join(source, found[0])


def _lfs_pointer(data):
    """What git records for a Git LFS file with this content; the component tree holds the content."""
    return (f"version https://git-lfs.github.com/spec/v1\noid sha256:{hashlib.sha256(data).hexdigest()}\n"
            f"size {len(data)}\n").encode()


def _unchanged(checkout, listing):
    """Refuse a component tree whose files are not those of the commit; an earlier test run could have edited it.
    Further files, such as generated ones, are not looked for."""
    for entry in filter(None, listing.split(b"\0")):
        (mode, kind, blob), name = entry.split(b"\t")[0].decode().split(), os.fsdecode(entry.split(b"\t", 1)[1])
        if kind != "blob":
            continue
        path = os.path.join(checkout, name)
        try:
            info = os.lstat(path)
            if mode == "120000" and stat.S_ISLNK(info.st_mode):
                data = os.fsencode(os.readlink(path))
            elif mode in _FILES and stat.S_ISREG(info.st_mode):
                with open(path, "rb") as stream:
                    data = stream.read()
            else:
                data = None
        except OSError as error:
            raise FixError(f"refused: the component tree lacks {name}: {error.strerror}")
        if data is None or _blob_id(data) != blob and _blob_id(_lfs_pointer(data)) != blob:
            raise FixError(f"refused: {name} in the component tree differs from the commit it was made from")


def _patched_files(scratch, base, patch, expected, directory):
    """{changed path: file with its patched content}, only if the patch gives exactly the expected tree."""
    scratch.git("read-tree", base)
    scratch.git("apply", "--cached", "--whitespace=nowarn", os.path.realpath(patch))
    tree = scratch.git("write-tree").decode().strip()
    if tree != expected:
        raise FixError(f"refused: the patch gives tree {tree}, not the one that was shown, {expected}")
    fields = scratch.git("diff-tree", "-r", "-z", "--raw", "--no-renames", "--no-abbrev", base, tree).split(b"\0")[:-1]
    if not fields:
        raise FixError("refused: the patch changes nothing")
    files = {}
    for number, (what, name) in enumerate(zip(fields[::2], fields[1::2])):
        old, new, _, blob, _ = what.decode()[1:].split()
        name = os.fsdecode(name)
        if old != new or old not in _FILES:  # an added or deleted file has mode 000000 on one side
            raise FixError(f"refused: {name} is added, deleted, renamed, a link or changes its mode; only the content "
                           "of existing files can be built")
        files[name] = os.path.join(directory, str(number))
        data = scratch.git("cat-file", "blob", blob)
        if _blob_id(data) != blob:  # git does not check what it reads
            raise FixError(f"refused: the clone holds a damaged copy of {name}")
        with open(files[name], "xb") as stream:
            stream.write(data)
    return files


@contextlib.contextmanager
def _kept(source):
    """Meanwhile darling-component-tree.py cannot configure the tree again: both arms need the same build."""
    # its lock file; a tree made by hand has none
    markers = glob.glob(os.path.join(glob.escape(os.path.dirname(source)), ".component-tree-*"))
    locks = []
    try:
        for marker in markers:
            try:
                locks.append(os.open(marker, os.O_RDONLY | os.O_NOFOLLOW))
                fcntl.flock(locks[-1], fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                raise FixError(f"darling-component-tree is working on {os.path.dirname(source)}. "
                               "Try again when it has ended.")
            except OSError as error:
                raise FixError(f"cannot lock {marker}: {error.strerror}")
        yield
    finally:
        for lock in locks:
            os.close(lock)


def build_arms(nightly, source, build_dir, clone, repository, base, patch, expected, image, out, sandbox, **options):
    """{"tree": id, "control": result, "patched": result}, each result as build.build gives it.

    source and build_dir are the configured component tree, clone the launcher's clean clone of repository, base the
    commit the patch was made against and expected the tree the user was shown. out must not exist yet; after a failure
    the caller deletes it."""
    for name, value in (("base commit", base), ("tree", expected)):
        if not _ID.fullmatch(value):
            raise FixError(f"the {name} {value!r} is not a full object id")
    source, out = os.path.realpath(source), os.path.realpath(out)
    checkout = _checkout(source, repository)
    try:
        os.mkdir(out, 0o700)
    except OSError as error:
        raise FixError(f"cannot create {out}: {error.strerror}")
    # No build step can write here: each of them sees only its own output directory.
    files = os.path.join(out, "patched-files")
    os.mkdir(files)
    scratch = _Scratch(clone, out)
    _unchanged(checkout, scratch.git("ls-tree", "-r", "-z", base))
    changed = _patched_files(scratch, base, patch, expected, files)
    prefix = os.path.relpath(checkout, source)
    overlays = {os.path.normpath(os.path.join(prefix, name)): path for name, path in changed.items()}
    with _kept(source):
        control = build.build(nightly, source, build_dir, image, os.path.join(out, "control"), sandbox, **options)
        patched = build.build(nightly, source, build_dir, image, os.path.join(out, "patched"), sandbox,
                              overlays=overlays, changed=list(overlays), **options)
    return {"tree": expected, "control": control, "patched": patched}
