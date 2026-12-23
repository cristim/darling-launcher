#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make the source and build tree from which tools/darling_fix rebuilds single libraries of one installed darlinghq
nightly. Run it with python3 -I; run it again to resume an interrupted run.

component-tree.json is written last, so a tree without it is unfinished. Nothing that already existed is deleted."""
import argparse
import fcntl
import hashlib
import http.client
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request

sys.path.append(os.path.dirname(os.path.realpath(__file__)))
from darling_fix import FixError, mapping  # noqa: E402

# the only places anything is fetched from; tests point them at local repositories
HOST = "https://github.com/"
MEDIA = "https://media.githubusercontent.com/media/"  # the content of Git LFS files, by commit and path
PROTOCOL = "https"
OWNER = "darlinghq"
# large submodules that are not fetched; their libraries cannot be rebuilt
SKIPPED = ("WebKit", "openjdk", "perl", "python", "python_modules", "ruby")
# the SDK links into these directories of left out submodules, and configure fails unless they resolve
_HEADERS = {"WebKit": ("WebKit", "JavaScriptCore"), "openjdk": ("JavaNativeFoundation",), "ruby": ("ruby",)}
# Darling's "stock" without python, ruby and perl, whose sources are left out
_COMPONENTS = "cli,dev_gui_common,dev_gui_frameworks_common,dev_gui_stubs_common,gui_frameworks,gui_stubs"
# one slice: the default on x86-64 is universal, which an override must not be
_ARCHS = {"x86_64": "x86_64", "aarch64": "arm64"}
# without a toolchain these four leave out the re-export of their Swift overlay, which the nightly has; each name is a
# project() call of its own directory. Network has a setting for it.
_REEXPORTERS = ("foundation", "AppKit", "CoreGraphics", "CoreText")
_PLACEHOLDERS = ("Foundation", "AppKit", "CoreGraphics", "CoreText", "Network")
# sizes in GiB of what each step adds, measured with nightly-20261221-a187a99405 (0.01, 0.2, 3.0, 0.3, 0.01) and rounded up
HISTORY, SUPERPROJECT, SUBMODULES, CONFIGURE, TOOLS = 0.1, 0.3, 3.1, 0.4, 0.1
_ID = re.compile(r"nightly-(\d{8})-([0-9a-f]{10})")
_LFS = b"version https://git-lfs.github.com/spec/"
_POINTER = re.compile(rb"version https://git-lfs\.github\.com/spec/v1\noid sha256:([0-9a-f]{64})\nsize (\d{1,12})\n")
_SETTINGS = ("core.hooksPath=/dev/null", "core.attributesFile=/dev/null", "credential.helper=",
             "http.followRedirects=false", "http.lowSpeedLimit=1000", "http.lowSpeedTime=120",
             "fetch.recurseSubmodules=false", "gc.auto=0", "maintenance.auto=false")


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *_):
        return None  # leaves the answer to the handler that raises HTTPError


_OPENER = urllib.request.build_opener(_NoRedirect)


def _sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        while part := stream.read(1 << 20):
            digest.update(part)
    return digest.hexdigest()


def _environment():
    # the host's compiler flags would end up in the build
    env = {name: value for name, value in os.environ.items()
           if not name.startswith("GIT_") and name not in ("CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS")}
    env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null", GIT_ATTR_NOSYSTEM="1", GIT_TERMINAL_PROMPT="0",
               GIT_ALLOW_PROTOCOL=PROTOCOL, GIT_NO_LAZY_FETCH="1", GIT_NO_REPLACE_OBJECTS="1", GIT_LFS_SKIP_SMUDGE="1")
    env.pop("SSH_ASKPASS", None)
    return env


def recorded_commit(data, nightly):
    """The abbreviated commit that the installer recorded for this nightly."""
    found = _ID.fullmatch(nightly)
    if not found:
        raise FixError(f"{nightly!r} is not a nightly id (nightly-<date>-<commit>)")
    path = os.path.join(data, "runtimes", nightly, "nightly-receipt.json")
    try:
        with open(path, encoding="utf-8") as stream:
            receipt = json.load(stream)
        recorded = receipt["date"], receipt["commit"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise FixError(f"{nightly} is not installed: cannot read its record {path}: {error}")
    if recorded != found.groups():
        raise FixError(f"refused {path}: it is the record of another build")
    return found[2]


def check_tools():
    """What configuring and building need, asked before anything is downloaded."""
    for tool in ("cmake", "ninja", "clang", "clang++", "llvm-config"):
        try:
            done = subprocess.run([tool, "--version"], env=_environment(), stdin=subprocess.DEVNULL,
                                  capture_output=True, text=True, errors="replace")
        except OSError as error:
            raise FixError(f"{tool} is needed: {error.strerror}")
        if done.returncode:
            raise FixError(f"{tool} is needed, and `{tool} --version` fails: {done.stderr.strip()[-500:]}")
        if tool == "cmake":
            found = re.search(r"cmake version (\d+)\.(\d+)", done.stdout)
            if not found or (int(found[1]), int(found[2])) < (3, 24):
                raise FixError("cmake 3.24 or newer is needed (for --fresh)")
    probe = ["clang", "-x", "c", "-", "-include", "vulkan/vulkan.h", "-shared", "-lvulkan", "-o", os.devnull]
    done = subprocess.run(probe, env=_environment(), input="", capture_output=True, text=True, errors="replace")
    if done.returncode:
        raise FixError("the Vulkan headers and loader are needed (for Metal and QuartzCore): "
                       + done.stderr.strip()[-500:])


class Tree:
    def __init__(self, path, nightly, reserve):
        """Takes an empty or new directory, or the unfinished tree of the same nightly."""
        self.root, self.reserve = os.path.realpath(path), reserve
        marker = f".component-tree-{nightly}"
        os.makedirs(self.root, exist_ok=True)
        present = os.listdir(self.root)
        if present and marker not in present:
            raise FixError(f"refused: {self.root} is not empty and is not a tree this script made for {nightly}")
        # git children inherit the lock, so it stays held while one outlives a killed run
        self.lock = os.open(os.path.join(self.root, marker), os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            raise FixError(f"another run is working on {self.root}")
        self.source, self.build = os.path.join(self.root, "source"), os.path.join(self.root, "build")
        self.done = os.path.join(self.root, "component-tree.json")
        self.git_dirs = set()
        self.checkouts = {}

    def report(self, step):
        """The size on disk, so that real figures can replace the estimates."""
        blocks = 0
        for current, directories, files in os.walk(self.root):
            blocks += sum(os.lstat(os.path.join(current, name)).st_blocks for name in directories + files)
        print(f"tree size after {step}: {blocks * 512 / (1 << 30):.2f} GiB", flush=True)

    def drop_git_data(self):
        """Removes the git directories listed when the tree was completed; only resuming needed them."""
        listing = os.path.join(self.root, ".git-data.json")
        if not os.path.exists(listing):
            return
        with open(listing, encoding="utf-8") as stream:
            names = json.load(stream)
        for name in names:
            if os.path.isdir(os.path.join(self.root, name)):
                shutil.rmtree(os.path.join(self.root, name))
        os.unlink(listing)
        self.report("removing the git data")

    def need(self, size, step):
        free = shutil.disk_usage(self.root).free / (1 << 30)
        if free < self.reserve + size:
            raise FixError(f"stopped before {step}: {free:.1f} GiB free, it needs about {size:.1f} GiB and "
                           f"{self.reserve:g} GiB are to stay free (--reserve-gb). Run again to resume.")

    def reexport_definitions(self):
        """The -D settings that make the _REEXPORTERS link their Swift placeholders without a toolchain."""
        # included by project(), so the value holds in those directories only; CMake reruns read it again
        include = os.path.join(self.root, "swift-reexports.cmake")
        content = b"set(SWIFT_TOOLCHAIN_FOUND TRUE)\n"
        try:
            with open(include, "rb") as stream:
                kept = stream.read() == content
        except FileNotFoundError:
            kept = False
        # only when it differs: a newer file would make ninja configure again
        if not kept:
            with open(include + ".new", "wb") as stream:
                stream.write(content)
            os.replace(include + ".new", include)
        return [f"CMAKE_PROJECT_{project}_INCLUDE={include}" for project in _REEXPORTERS]

    def run(self, argv, env, capture=False):
        try:
            done = subprocess.run(argv, cwd=self.root, env=env, stdin=subprocess.DEVNULL, pass_fds=(self.lock,),
                                  stdout=subprocess.PIPE if capture else None)
        except OSError as error:
            raise FixError(f"cannot run {argv[0]}: {error.strerror}")
        if done.returncode:
            raise FixError(f"{os.path.basename(argv[0])} failed with status {done.returncode}: {' '.join(argv[-6:])}")
        return done.stdout

    def git(self, git_dir, *args, work=None, capture=True):
        env = {**_environment(), "HOME": self.root, "GIT_DIR": git_dir}
        if work:
            env["GIT_WORK_TREE"] = work
        return self.run(["git", *(part for s in _SETTINGS for part in ("-c", s)), *args], env, capture)

    def has(self, git_dir, revision):
        """The full id of a commit that is already there, else None."""
        env = {**_environment(), "GIT_DIR": git_dir}
        done = subprocess.run(["git", "rev-parse", "--verify", "-q", revision + "^{commit}"], cwd=self.root, env=env,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        return done.stdout.decode().strip() if done.returncode == 0 else None

    def repository(self, git_dir, *init):
        self.git_dirs.add(git_dir)
        # left by a run that was killed; the lock on the tree shows that no git of ours is still running
        for name in ("HEAD", "config", "index", "shallow"):
            if os.path.lexists(os.path.join(git_dir, name + ".lock")):
                os.unlink(os.path.join(git_dir, name + ".lock"))
        pack = os.path.join(git_dir, "objects", "pack")
        for name in os.listdir(pack) if os.path.isdir(pack) else ():
            if name.startswith("tmp_"):
                os.unlink(os.path.join(pack, name))
        self.git(git_dir, "init", "-q", "--template=", *init)

    def full_commit(self, short):
        """The record holds ten digits and a server only hands out full ids, so look it up in the history."""
        history = os.path.join(self.root, "history.git")
        self.repository(history, "--bare")
        if not self.has(history, short):
            self.need(HISTORY, "fetching the commit history")
            self.git(history, "fetch", "--no-tags", "--filter=tree:0", f"{HOST}{OWNER}/darling.git", "HEAD",
                     capture=False)
            self.report("the history")
        commit = self.has(history, short)
        if not commit or not re.fullmatch(r"[0-9a-f]{40}", commit) or not commit.startswith(short):
            raise FixError(f"the history of {OWNER}/darling has no single commit {short}")
        return commit

    def checkout(self, path, repository, commit, size, step):
        """The files of one commit, byte for byte, in path. size GiB are needed only if it has to be fetched."""
        git_dir = os.path.join(path, ".git")
        os.makedirs(path, exist_ok=True)
        self.repository(git_dir)
        os.makedirs(os.path.join(git_dir, "info"), exist_ok=True)
        with open(os.path.join(git_dir, "info", "attributes"), "w", encoding="utf-8") as stream:
            stream.write("* -text -ident -filter -working-tree-encoding\n")
        if not self.has(git_dir, commit):
            self.need(size, step)
            print(f"fetching {repository} into {os.path.relpath(path, self.root)}", flush=True)
            self.git(git_dir, "fetch", "--no-tags", "--depth=1", "--no-recurse-submodules",
                     f"{HOST}{repository}.git", commit, work=path, capture=False)
        self.git(git_dir, "checkout", "-q", "--force", "--detach", commit, work=path)
        head = self.git(git_dir, "rev-parse", "HEAD", work=path).decode().strip()
        if head != commit:
            raise FixError(f"{repository}: checked out {head}, not {commit}")
        self.checkouts[path] = repository, commit

    def submodules(self, path, skipped):
        """Fetches what <path> pins, recursively. Returns {path below <path>: (repository, commit)} of what it pins
        directly and was fetched; what was not fetched is added to skipped."""
        listing = self.git(os.path.join(path, ".git"), "ls-tree", "-r", "-z", "HEAD", work=path)
        links = {}
        for entry in filter(None, listing.split(b"\0")):
            about, name = entry.split(b"\t", 1)
            mode, _, blob = about.decode().split()
            if mode == "160000":
                links[os.fsdecode(name)] = blob
        if not links:
            return {}
        modules = os.path.join(path, ".gitmodules")
        urls = {} if os.path.islink(modules) or not os.path.isfile(modules) else mapping.submodules(path)
        top, fetched = path == self.source, {}
        if top:
            # darling-verify-build reads every one of these, so one it cannot read is refused before the download
            for url in urls.values():
                mapping._repository(url)
        for number, (name, commit) in enumerate(sorted(links.items())):
            target = os.path.join(path, name)
            shown = os.path.relpath(target, self.source)
            if any(part in ("", ".", "..", ".git") for part in name.split("/")) or os.path.realpath(target) != target:
                raise FixError(f"refused the submodule path {shown!r}: it leads elsewhere")
            if top and os.path.basename(name) in SKIPPED:
                skipped.append(f"{shown}: left out, so no library of {urls.get(name, name)!r} can be rebuilt, and code "
                               "that includes its headers will not compile")
                continue
            url = urls.get(name, "")
            # mapping reads relative and GitHub URLs; the URL itself is never given to git
            try:
                owner, _, leaf = mapping._repository(url).partition("/")
            except FixError:
                owner = leaf = ""
            if owner != OWNER:
                skipped.append(f"{shown}: not a {OWNER} repository on GitHub ({url!r})")
                continue
            size = SUBMODULES * (len(links) - number) / len(links) if top else 0
            self.checkout(target, f"{owner}/{leaf}", commit, size, f"fetching {shown}")
            fetched[name] = (f"{owner}/{leaf}", commit)
            self.submodules(target, skipped)
        return fetched

    def lfs_pointers(self):
        for current, directories, files in os.walk(self.source):
            if ".git" in directories:
                directories.remove(".git")
            for name in files:
                path = os.path.join(current, name)
                if os.path.isfile(path) and not os.path.islink(path) and os.path.getsize(path) < 1024:
                    with open(path, "rb") as stream:
                        if stream.read(len(_LFS)) == _LFS:
                            yield path

    def fetch_lfs(self):
        """Puts the content in place of the Git LFS pointers; Darling does not configure without the Swift libraries.
        The repositories' own .lfsconfig names other servers, so neither it nor git-lfs is used; the pointer's hash
        decides. What GitHub does not hold, such as ICU's data file, stays a pointer."""
        store = os.path.join(self.root, "lfs")
        self.git_dirs.add(store)  # a rerun checks the pointers out again and takes the content from here
        os.makedirs(store, exist_ok=True)
        for path in sorted(self.lfs_pointers()):
            shown = os.path.relpath(path, self.source)
            with open(path, "rb") as stream:
                found = _POINTER.fullmatch(stream.read())
            if not found:
                print(f"Git LFS pointer of an unknown form, stays as it is: {shown!r}")
                continue
            digest, size = found[1].decode(), int(found[2])
            top = os.path.dirname(path)
            while top not in self.checkouts:
                top = os.path.dirname(top)
            repository, commit = self.checkouts[top]
            kept = os.path.join(store, digest)
            self.need(2 * size / (1 << 30), f"fetching {shown}")
            if not os.path.exists(kept) or _sha256(kept) != digest:
                print(f"fetching the content of {shown!r} ({size} bytes)", flush=True)
                url = f"{MEDIA}{repository}/{commit}/{urllib.parse.quote(os.fsencode(os.path.relpath(path, top)))}"
                try:
                    self.download(url, kept, digest, size, shown)
                except urllib.error.HTTPError as error:
                    if error.code != 404:
                        raise FixError(f"cannot fetch the content of {shown!r}: {error}")
                    print(f"not on GitHub, stays a Git LFS pointer: {shown!r}")
                    continue
            shutil.copyfile(kept, path)

    def download(self, url, target, digest, size, shown):
        left = size + 1  # one more, to notice a file that is too long
        try:
            with _OPENER.open(url, timeout=120) as answer, open(target + ".new", "wb") as out:
                while left and (part := answer.read(min(left, 1 << 20))):
                    left -= len(part)
                    out.write(part)
        except urllib.error.HTTPError:
            raise
        except (OSError, http.client.HTTPException) as error:
            raise FixError(f"cannot fetch the content of {shown!r}: {error}")
        if left > 1:
            raise FixError(f"the download of {shown!r} ended {left - 1} bytes early. Run again to resume.")
        if _sha256(target + ".new") != digest:
            raise FixError(f"refused the content of {shown!r}: it is not the file that its Git LFS pointer names")
        os.replace(target + ".new", target)

    def settings(self, arch, definitions):
        # no Swift toolchain of the host's, so that two hosts configure alike; the user's -D comes later and wins
        fixed = ["CMAKE_BUILD_TYPE=Release", "ENABLE_TESTS=OFF", "CMAKE_C_COMPILER=clang",
                 "CMAKE_CXX_COMPILER=clang++", "CMAKE_ASM_COMPILER=clang", f"COMPONENTS={_COMPONENTS}",
                 f"DARLING_ARCHS={arch}", "DARLING_SKIP_UNITS=openjdk", "ENABLE_METAL=ON", "SWIFT_TOOLCHAIN=OFF",
                 "DARLING_REEXPORT_SWIFT_OVERLAYS=ON",
                 # Darling sets it too, but a first configure loses that; the nightly's libraries have no rpath
                 "CMAKE_SKIP_RPATH=ON"]
        given = [d.split("=", 1)[1] for d in definitions if d.startswith(("SWIFT_TOOLCHAIN=", "SWIFT_TOOLCHAIN:"))]
        if not given or given[-1] in ("OFF", "NO", "FALSE", "0", "N"):
            fixed += self.reexport_definitions()
        return [*fixed, *definitions]

    def configure_and_build(self, commit, jobs, settings):
        self.need(CONFIGURE, "configuring")
        print(f"configuring: CMake and ninja now run code from {OWNER} at commit {commit} with your user rights",
              flush=True)
        # --fresh, so that a -D left out on a rerun does not live on in the cache; what was built stays
        self.run(["cmake", "--fresh", "-G", "Ninja", "-S", self.source, "-B", self.build,
                  *(f"-D{d}" for d in settings)], _environment())
        # the link commands name the ld64 they need, whose file name depends on the architecture
        with open(os.path.join(self.build, "build.ninja"), encoding="utf-8", errors="surrogateescape") as stream:
            linkers = {os.path.relpath(found, self.build)
                       for found in re.findall(r"-fuse-ld=(/[^\s$]+)", stream.read())
                       if found.startswith(self.build + os.sep)}
        if not linkers:
            raise FixError("the configured build names no linker of its own (-fuse-ld=)")
        index = mapping.Index(self.build)
        missing = []
        for name in _PLACEHOLDERS:
            framework = re.compile(rf"/System/Library/Frameworks/{name}\.framework/Versions/\w+/{name}")
            # only the framework's own link step counts
            flags = [index.flags[target.output] for install, targets in index.targets.items()
                     if framework.fullmatch(install) for target in targets]
            if not any(re.search(rf"-reexport_library,\S*libswift{name}_placeholder\.dylib", f) for f in flags):
                missing.append(f"libswift{name}")
        if missing:
            raise FixError(f"the configured build does not re-export {', '.join(missing)}, as the nightly does")
        tools = [*sorted(linkers), "src/buildtools/adhoc-sign"]
        self.report("configuring")
        self.need(TOOLS, "building the linker and signer")
        self.run(["ninja", "-C", self.build, f"-j{jobs}", *tools], _environment())
        for tool in tools:
            if not os.access(os.path.join(self.build, tool), os.X_OK):
                raise FixError(f"ninja did not make {tool}")
        self.report("building the linker and signer")


def record(tree, commit, repos, settings):
    temporary = tree.done + ".new"
    with open(temporary, "w", encoding="utf-8") as stream:
        json.dump({"commit": commit, "repos": repos, "settings": settings}, stream, indent=2)
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(temporary, tree.done)


def configure_again(tree, jobs, settings):
    """For a complete tree. False when it already has these settings."""
    try:
        with open(tree.done, encoding="utf-8") as stream:
            done = json.load(stream)
        commit, repos, before = done["commit"], done["repos"], done.get("settings")
    except (ValueError, KeyError, TypeError, AttributeError):
        raise FixError(f"{tree.done} is damaged. Move it aside to have the tree made again.")
    if before == settings:
        return False
    check_tools()
    # after a failure the build has neither the old settings nor these, so the next run configures whatever it asks for
    record(tree, commit, repos, None)
    tree.configure_and_build(commit, jobs, settings)
    record(tree, commit, repos, settings)
    return True


def make(tree, nightly_commit, jobs, settings):
    fresh = not os.path.exists(os.path.join(tree.source, ".git"))
    if fresh:
        # a GiB of margin, as another nightly can be larger
        tree.need(HISTORY + SUPERPROJECT + SUBMODULES + CONFIGURE + TOOLS + 1, "starting")
    commit = tree.full_commit(nightly_commit)
    tree.checkout(tree.source, f"{OWNER}/darling", commit, SUPERPROJECT, "fetching the superproject")
    tree.report("the superproject")
    skipped = []
    modules = tree.submodules(tree.source, skipped)
    tree.report("the submodules")
    tree.fetch_lfs()
    for module, headers in _HEADERS.items():
        directory = os.path.join(tree.source, "src", "external", module)
        if os.path.isdir(directory):
            for name in headers:
                os.makedirs(os.path.join(directory, "darling", "include", name), exist_ok=True)
    tree.configure_and_build(commit, jobs, settings)

    repos = {f"{OWNER}/darling": {"path": "source", "sha": commit}}
    names = [repository for repository, _ in modules.values()]
    for path, (repository, sha) in modules.items():
        # one that is checked out several times cannot be rebuilt, and has no single commit
        if names.count(repository) == 1:
            repos[repository] = {"path": f"source/{path}", "sha": sha}
    for line in skipped:
        print(f"not fetched: {line}")
    # listed before the tree counts as complete, so that a later run can finish the removal
    with open(os.path.join(tree.root, ".git-data.json"), "w", encoding="utf-8") as stream:
        json.dump([os.path.relpath(git_dir, tree.root) for git_dir in tree.git_dirs], stream)
    record(tree, commit, repos, settings)
    # darling-verify-build and the launcher read the files alone
    tree.drop_git_data()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("nightly", help="id of an installed nightly, see `darling-launcher nightly installed`")
    parser.add_argument("--data", default=os.path.expanduser("~/.darling-launcher"), help="the launcher's data folder")
    parser.add_argument("--reserve-gb", type=float, default=4, help="GiB to leave free (default 4)")
    parser.add_argument("--jobs", type=int, default=2, help="parallel ninja jobs (default 2)")
    parser.add_argument("-D", dest="definitions", action="append", default=[], metavar="NAME=VALUE",
                        help="further CMake setting")
    args = parser.parse_args(argv)
    if args.jobs < 1:
        parser.error("--jobs has to be at least 1")
    if not 0 <= args.reserve_gb < float("inf"):
        parser.error("--reserve-gb has to be a number of GiB, 0 or more")
    arch = _ARCHS.get(platform.machine())
    try:
        if not arch:
            raise FixError(f"Darling cannot be built on this architecture: {platform.machine()}")
        short = recorded_commit(args.data, args.nightly)
        tree = Tree(os.path.join(args.data, "component-trees", args.nightly), args.nightly, args.reserve_gb)
        try:
            settings = tree.settings(arch, args.definitions)
            if os.path.exists(tree.done):
                tree.drop_git_data()
                if not configure_again(tree, args.jobs, settings):
                    print(f"the component tree is already complete: {tree.root}")
                    return 0
            else:
                check_tools()
                make(tree, short, args.jobs, settings)
        finally:
            os.close(tree.lock)
    except (FixError, OSError) as error:
        print(f"darling-component-tree: {error}", file=sys.stderr)
        return 1
    print(f"component tree ready: {tree.root} (source/ and build/)")
    print("Not rebuildable yet: any library that contains Swift code, such as Speech, WidgetKit, SwiftUI or Combine.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
