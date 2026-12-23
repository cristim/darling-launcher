#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/darling-component-tree.py against local bare repositories, with a fake cmake and ninja."""
import contextlib
import fcntl
import hashlib
import http.server
import importlib.util
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.error
from unittest import mock

TOOLS = pathlib.Path(__file__).resolve().parent.parent / "tools"
spec = importlib.util.spec_from_file_location("component_tree", TOOLS / "darling-component-tree.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
from darling_fix import patched  # noqa: E402

FAKE = f"#!{sys.executable} -I\n" + r'''
import json, os, sys
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
if args == ["--version"]:
    print(os.environ.get("FAKE_VERSION", "cmake version 4.1.0"))
    sys.exit(0)
if "-lvulkan" in args:
    sys.exit(os.environ.get("FAKE_NO_VULKAN"))
if {"CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS"} & set(os.environ):
    sys.exit("the host's compiler flags reached the build")
with open(os.environ["FAKE_LOG"], "a") as log:
    log.write(json.dumps([name, args]) + "\n")
if name == os.environ.get("FAKE_FAIL"):
    sys.exit(1)
if name == "cmake":
    source, build = args[args.index("-S") + 1], args[args.index("-B") + 1]
    # the two ways in which a real configure of a tree with submodules left out fails
    defines = dict(a[2:].split("=", 1) for a in args if a.startswith("-D"))
    components = defines.get("COMPONENTS", "stock").split(",")
    for component in ("python", "ruby", "perl"):
        path = os.path.join(source, "src/external", component)
        if (component in components or "stock" in components) and os.path.isdir(path) and not os.listdir(path):
            sys.exit(f"add_subdirectory: {path} has no CMakeLists.txt")
    jdk = os.path.join(source, "src/external/openjdk")
    if os.path.isdir(jdk) and defines.get("DARLING_SKIP_UNITS") != "openjdk":
        sys.exit(f"add_subdirectory: {jdk} has no CMakeLists.txt")
    include = os.path.join(source, "framework-include")
    for entry in os.listdir(include) if os.path.isdir(include) else ():
        if not os.path.isdir(os.path.join(include, entry)):
            sys.exit(f"the SDK header directory {entry} does not resolve")
    os.makedirs(build, exist_ok=True)
    with open(os.path.join(build, "build.ninja"), "w") as out:
        # a directory re-exports its overlay only if it sees a toolchain; Network also with its own setting
        found = defines.get("SWIFT_TOOLCHAIN", "") not in ("", "OFF")
        for library, project, version in (("Foundation", "foundation", "C"), ("AppKit", "AppKit", "C"),
                                          ("CoreGraphics", "CoreGraphics", "A"), ("CoreText", "CoreText", "A"),
                                          ("Network", "Network", "A")):
            include = defines.get(f"CMAKE_PROJECT_{project}_INCLUDE")
            if (found or include and "set(SWIFT_TOOLCHAIN_FOUND TRUE)" in open(include).read()
                    or library == "Network" and defines.get("DARLING_REEXPORT_SWIFT_OVERLAYS") == "ON"):
                name = f"/System/Library/Frameworks/{library}.framework/Versions/{version}/{library}"
                # FAKE_ELSEWHERE: the re-export of that library lands on another target's link step
                if os.environ.get("FAKE_ELSEWHERE") == library:
                    name = "/usr/lib/libother.dylib"
                out.write(f"build {library}: C_SHARED_LIBRARY_LINKER__x {library}.o\n"
                          f"  LINK_FLAGS = -Wl,-dylib_install_name,{name} "
                          f"-Wl,-reexport_library,{build}/libswift{library}_placeholder.dylib\n")
        out.write("  LINK_FLAGS = -shared -fuse-ld=lld\n" if os.environ.get("FAKE_NO_LD") else
                  f"  LINK_FLAGS = -shared -fuse-ld={build}/src/ld/x86_64-apple-darwin20-ld -Wl,x\n")
elif not os.environ.get("FAKE_NO_TOOLS"):
    held = [os.path.basename(os.path.realpath("/proc/self/fd/" + fd)) for fd in os.listdir("/proc/self/fd")]
    with open(os.environ["FAKE_LOG"] + ".held", "w") as out:
        out.write("\n".join(held))
    build = args[args.index("-C") + 1]
    for target in args[args.index("-C") + 3:]:
        path = os.path.join(build, target)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w"):
            pass
        os.chmod(path, 0o755)
'''
CONTENT = "big file\n"


def pointer(content):
    return (f"version https://git-lfs.github.com/spec/v1\noid sha256:{hashlib.sha256(content.encode()).hexdigest()}\n"
            f"size {len(content)}\n")


CMAKE = shutil.which("cmake")  # the real one; the tests put a fake before it


class ComponentTree(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name).resolve()
        self.host, self.data = self.root / "host", self.root / "data"
        self.log, self.ran = self.root / "log", self.root / "ran"
        home = self.root / "home"
        for name in ("cmake", "ninja", "clang", "clang++", "llvm-config"):
            self.put(self.root / "bin" / name, FAKE)
            os.chmod(self.root / "bin" / name, 0o755)
        # a user's git settings that would redirect the fetch or run a program
        self.put(self.root / "template/hooks/post-checkout", f"#!/bin/sh\ntouch {self.ran}\n")
        os.chmod(self.root / "template/hooks/post-checkout", 0o755)
        for config in (home / ".gitconfig", home / "xdg/git/config"):  # another HOME hides only the first
            self.put(config, f'[url "file:///nowhere/"]\n\tinsteadOf = file://{self.host}/\n'
                             f"[core]\n\thooksPath = {self.root}/template/hooks\n")
        self.env = {"PATH": f"{self.root}/bin:{os.environ['PATH']}", "HOME": str(home), "XDG_CONFIG_HOME": str(home / "xdg"), "FAKE_LOG": str(self.log),
                    "GIT_TEMPLATE_DIR": str(self.root / "template"), "TMPDIR": str(self.root),
                    "CFLAGS": "-m32", "CXXFLAGS": "-m32", "CPPFLAGS": "-m32", "LDFLAGS": "-m32"}
        for patch in (mock.patch.dict(os.environ, self.env, clear=True),
                      mock.patch.object(tool, "HOST", f"file://{self.host}/"),
                      mock.patch.object(tool, "MEDIA", f"file://{self.host}/media/"),
                      mock.patch.object(tool, "PROTOCOL", "file"),
                      mock.patch.object(tool.platform, "machine", lambda: "x86_64"),
                      # the machine's own free space must not decide a test
                      mock.patch.object(tool.shutil, "disk_usage", lambda path: mock.Mock(free=1 << 50))):
            patch.start()
            self.addCleanup(patch.stop)

        self.y = self.repository("darling-y", {"y.c": "int y;\n"})
        self.x = self.repository("darling-x", {"x.c": "int x;\n", ".gitattributes": "* text eol=crlf\n",
                                               "a dir/b#.bin": pointer(CONTENT + "x")},
                                 {"deps/y": ("../darling-y.git", self.y),
                                  "deps/other": ("https://github.com/other/o.git", self.y),
                                  "deps/evil": (f"ext::touch {self.ran}", self.y),
                                  "deps/local": (f"file://{self.host}/darlinghq/darling-y.git", self.y)})
        links = {
            "src/external/ruby": ("../darling-ruby.git", self.y),
            "src/external/openjdk": ("../openjdk.git", self.y),
            "src/external/perl": ("../darling-perl.git", self.y),
            "src/external/python": ("../darling-python.git", self.y),
            "src/external/x": ("../darling-x.git", self.x),
            "src/external/twice": ("https://github.com/darlinghq/darling-y.git", self.y),
            "src/external/again": ("git@github.com:darlinghq/darling-y.git", self.y),
            "src/external/WebKit": ("../darling-WebKit.git", self.y),
            "src/external/swift-system": ("https://github.com/apple/swift-system.git", self.y),
        }
        headers = {f"framework-include/{name}": f"../src/external/{module}/darling/include/{directory}"
                   for name, module, directory in (("WebKit", "WebKit", "WebKit"), ("Ruby", "ruby", "ruby"),
                                                   ("JavaScriptCore", "WebKit", "JavaScriptCore"),
                                                   ("JavaNativeFoundation", "openjdk", "JavaNativeFoundation"))}
        self.commit = self.repository("darling", {"src/a.c": "int a;\n", "data.bin": pointer(CONTENT)}, links, headers)
        self.media = self.host / "media/darlinghq/darling" / self.commit / "data.bin"
        self.put(self.media, CONTENT)
        self.put(self.host / "media/darlinghq/darling-x" / self.x / "a dir/b#.bin", CONTENT + "x")
        self.later = self.repository("darling", {"src/a.c": "int later;\n"})
        self.nightly = self.install(self.commit[:10])
        self.tree = self.data / "component-trees" / self.nightly

    def put(self, path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def git(self, cwd, *args):
        env = {"PATH": os.environ["PATH"], "HOME": "/nonexistent", "GIT_CONFIG_NOSYSTEM": "1",
               "GIT_CONFIG_GLOBAL": "/dev/null",
               **{f"GIT_{who}_{what}": "x" for who in ("AUTHOR", "COMMITTER") for what in ("NAME", "EMAIL")}}
        return subprocess.run(["git", *args], cwd=cwd, env=env, check=True, capture_output=True).stdout

    def repository(self, name, files, links=None, symlinks=None):
        work = self.root / "work" / name
        if not work.exists():
            work.mkdir(parents=True)
            self.git(work, "init", "-q", "--template=")
        for path, text in files.items():
            self.put(work / path, text)
            os.chmod(work / path, 0o755 if path.endswith(".bin") else 0o644)
        for path, target in (symlinks or {}).items():
            (work / path).parent.mkdir(parents=True, exist_ok=True)
            os.symlink(target, work / path)
        self.git(work, "add", *files, *(symlinks or {}))
        for path, (url, sha) in (links or {}).items():
            with open(work / ".gitmodules", "a") as stream:
                stream.write(f'[submodule "{path}"]\n\tpath = {path}\n\turl = {url}\n')
            self.git(work, "update-index", "--add", "--cacheinfo", f"160000,{sha},{path}")
        if links:
            self.git(work, "add", ".gitmodules")
        self.git(work, "commit", "-q", "-m", "x")
        bare = self.host / "darlinghq" / f"{name}.git"
        if not bare.exists():
            self.git(self.root, "init", "-q", "--bare", "--template=", str(bare))
            self.git(bare, "config", "uploadpack.allowFilter", "true")
        self.git(work, "push", "-q", str(bare), "HEAD:master")
        self.git(bare, "symbolic-ref", "HEAD", "refs/heads/master")
        return self.git(work, "rev-parse", "HEAD").decode().strip()

    def install(self, short, **changes):
        nightly = f"nightly-20261221-{short}"
        self.put(self.data / "runtimes" / nightly / "nightly-receipt.json",
                 json.dumps({"date": "20261221", "commit": short, **changes}))
        return nightly

    def run_tool(self, *args, nightly=None):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = tool.main([nightly or self.nightly, "--data", str(self.data), "--reserve-gb", "0", *args])
        return status, out.getvalue() + err.getvalue()

    def calls(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()] if self.log.exists() else []

    def refused(self, message, *args, **kwargs):
        status, output = self.run_tool(*args, **kwargs)
        self.assertEqual(status, 1, output)
        self.assertIn(message, output)
        self.assertFalse((self.tree / "component-tree.json").exists())

    def test_makes_the_tree_of_exactly_the_recorded_commit(self):
        status, output = self.run_tool()
        self.assertEqual(status, 0, output)
        source = self.tree / "source"
        made = json.loads((self.tree / "component-tree.json").read_text())
        self.assertEqual([f"-D{d}" for d in made.pop("settings")], self.calls()[0][1][7:])
        self.assertEqual(made, {
            "commit": self.commit,
            "repos": {"darlinghq/darling": {"path": "source", "sha": self.commit},
                      "darlinghq/darling-x": {"path": "source/src/external/x", "sha": self.x}}})
        self.assertEqual((source / "src/a.c").read_text(), "int a;\n")
        self.assertEqual((source / "src/external/x/x.c").read_bytes(), b"int x;\n")
        self.assertEqual((source / "src/external/x/deps/y/y.c").read_text(), "int y;\n")
        self.assertIn("no library of '../openjdk.git' can be rebuilt", output)
        self.assertIn("Not rebuildable yet: any library that contains Swift code", output)
        include = self.tree / "swift-reexports.cmake"
        self.assertEqual(include.read_text(), "set(SWIFT_TOOLCHAIN_FOUND TRUE)\n")
        for step in ("the history", "the superproject", "the submodules", "configuring", "building the linker and signer",
                     "removing the git data"):
            self.assertIn(f"tree size after {step}: ", output)
        self.assertEqual(list(self.tree.rglob(".git")) + list(self.tree.glob("history.git")), [])
        for left_out in ("perl", "python", "swift-system", "x/deps/other", "x/deps/evil", "x/deps/local"):
            self.assertEqual(list((source / "src/external" / left_out).iterdir()), [])
            self.assertIn(f"not fetched: src/external/{left_out}", output)
        self.assertEqual((source / "data.bin").read_text(), CONTENT)
        self.assertTrue(os.access(source / "data.bin", os.X_OK))
        self.assertEqual((source / "src/external/x/a dir/b#.bin").read_text(), CONTENT + "x")
        self.assertFalse((self.tree / "lfs").exists())
        self.assertFalse(self.ran.exists())
        # what darling-verify-build checks before it builds
        checkout = patched._checkout(str(source), "darlinghq/darling-x")
        listing = self.git(self.root / "work/darling-x", "ls-tree", "-r", "-z", self.x)
        patched._unchanged(checkout, listing)
        (source / "src/external/x/a dir/b#.bin").write_text(CONTENT + "y")
        with self.assertRaisesRegex(tool.FixError, "differs from the commit"):
            patched._unchanged(checkout, listing)
        build = str(self.tree / "build")
        configure, ninja = self.calls()
        self.assertIn("-DSWIFT_TOOLCHAIN=OFF", configure[1])
        self.assertIn("-DENABLE_METAL=ON", configure[1])
        self.assertIn("-DCMAKE_SKIP_RPATH=ON", configure[1])
        self.assertIn("-DDARLING_REEXPORT_SWIFT_OVERLAYS=ON", configure[1])
        self.assertEqual(configure[1][:7], ["--fresh", "-G", "Ninja", "-S", str(source), "-B", build])
        self.assertIn("-DCMAKE_C_COMPILER=clang", configure[1])
        self.assertIn("-DCOMPONENTS=cli,dev_gui_common,dev_gui_frameworks_common,dev_gui_stubs_common,gui_frameworks,"
                      "gui_stubs", configure[1])
        self.assertIn("-DDARLING_ARCHS=x86_64", configure[1])
        # a child that outlives a killed run keeps the tree locked
        self.assertIn(f".component-tree-{self.nightly}", pathlib.Path(f"{self.log}.held").read_text())
        self.assertEqual(ninja, ["ninja", ["-C", build, "-j2", "src/ld/x86_64-apple-darwin20-ld", "src/buildtools/adhoc-sign"]])

    def test_refuses_a_submodule_url_that_the_build_could_not_read(self):
        hostile = {"src/external/evil": (f"ext::touch {self.ran}", self.y)}
        nightly = self.install(self.repository("darling", {"src/a.c": "int b;\n"}, hostile)[:10])
        self.refused("cannot tell the repository", nightly=nightly)
        self.assertFalse(self.ran.exists())
        source = self.data / "component-trees" / nightly / "source"
        self.assertEqual(list((source / "src/external/x").iterdir()), [])

    def test_jobs_and_cmake_settings_are_passed_on(self):
        status, output = self.run_tool("--jobs", "5", "-D", "SWIFT_TOOLCHAIN=/s")
        self.assertEqual(status, 0, output)
        configure, ninja = self.calls()
        self.assertEqual([a for a in configure[1] if "SWIFT_TOOLCHAIN" in a],
                         ["-DSWIFT_TOOLCHAIN=OFF", "-DSWIFT_TOOLCHAIN=/s"])
        self.assertEqual([a for a in configure[1] if a.startswith("-DCMAKE_PROJECT_")], [])
        self.assertFalse((self.tree / "swift-reexports.cmake").exists())
        self.assertIn("-j5", ninja[1])

    def test_resumes_after_an_interruption_without_fetching_again(self):
        os.environ["FAKE_FAIL"] = "ninja"
        self.refused("ninja failed")
        del os.environ["FAKE_FAIL"]
        self.host.rename(self.root / "offline")
        left = [self.tree / "source/.git" / f"{name}.lock" for name in ("config", "index", "HEAD", "shallow")]
        left += [self.tree / where / "objects/pack/tmp_pack_x" for where in ("source/.git", "history.git")]
        for path in left:
            self.put(path, "")
        (self.tree / "source/src/a.c").write_text("half written")
        os.environ["FAKE_FAIL"] = "cmake"
        self.refused("cmake failed")
        del os.environ["FAKE_FAIL"]
        self.assertEqual([path for path in left if path.exists()], [])
        status, output = self.run_tool()
        self.assertEqual(status, 0, output)
        self.assertEqual((self.tree / "source/src/a.c").read_text(), "int a;\n")
        calls = len(self.calls())
        status, output = self.run_tool()
        self.assertIn("already complete", output)
        self.assertEqual((status, len(self.calls())), (0, calls))

    def test_configures_a_complete_tree_again_for_other_settings(self):
        self.assertEqual(self.run_tool()[0], 0)
        record = self.tree / "component-tree.json"
        made = json.loads(record.read_text())
        (self.tree / "source/src/a.c").write_text("kept")
        self.host.rename(self.root / "offline")
        os.environ["FAKE_FAIL"] = "ninja"
        self.assertEqual(self.run_tool("-D", "X=1")[0], 1)
        del os.environ["FAKE_FAIL"]
        self.assertEqual(json.loads(record.read_text()), {**made, "settings": None})
        calls = len(self.calls())
        self.assertNotIn("already complete", self.run_tool()[1])  # the failed run had left X=1 in the build
        self.assertEqual(len(self.calls()), calls + 2)
        self.assertEqual(json.loads(record.read_text()), made)
        with mock.patch.object(tool, "check_tools", side_effect=tool.FixError("cmake is needed")):
            self.assertIn("cmake is needed", self.run_tool("-D", "X=1")[1])
        self.assertEqual(json.loads(record.read_text()), made)
        status, output = self.run_tool("-D", "X=1")
        self.assertEqual(status, 0, output)
        self.assertEqual(json.loads(record.read_text()), {**made, "settings": [*made["settings"], "X=1"]})
        self.assertIn("-DX=1", self.calls()[-2][1])
        self.assertEqual((self.tree / "source/src/a.c").read_text(), "kept")
        self.assertIn("already complete", self.run_tool("-D", "X=1")[1])
        del made["settings"]  # as made before settings were recorded
        record.write_text(json.dumps(made))
        calls = len(self.calls())
        self.assertEqual(self.run_tool()[0], 0)
        self.assertEqual(len(self.calls()), calls + 2)

    def test_a_complete_tree_is_left_as_it_is(self):
        self.assertEqual(self.run_tool()[0], 0)
        include = self.tree / "swift-reexports.cmake"
        os.utime(include, (1, 1))
        self.assertIn("already complete", self.run_tool()[1])
        self.assertEqual(include.stat().st_mtime, 1)
        content = include.read_text()
        include.write_text("")
        self.assertEqual(self.run_tool()[0], 0)
        self.assertEqual(include.read_text(), content)
        record = self.tree / "component-tree.json"
        for damaged in ("", "[]", "{}", '{"commit": "a"}'):
            with self.subTest(damaged):
                record.write_text(damaged)
                status, output = self.run_tool()
                self.assertEqual((status, record.read_text()), (1, damaged))
                self.assertIn("component-tree.json is damaged", output)

    def test_refuses_lfs_content_that_the_pointer_does_not_name(self):
        for content, message in ((CONTENT[:-1], "ended 1 bytes early"), (CONTENT + "x", "refused the content of 'data.bin'"),
                                 (CONTENT.upper(), "refused the content of 'data.bin'")):
            with self.subTest(content):
                self.media.write_text(content)
                self.refused(message)
        self.media.unlink()
        self.refused("cannot fetch the content of 'data.bin'")
        self.assertEqual(self.calls(), [])
        self.put(self.media, CONTENT)
        self.assertEqual(self.run_tool()[0], 0)

    def test_leaves_the_pointer_of_a_file_that_github_does_not_hold(self):
        def answer(code):
            return mock.patch.object(tool._OPENER, "open",
                                     side_effect=lambda url, **_: (_ for _ in ()).throw(
                                         urllib.error.HTTPError(url, code, "x", {}, None)))
        with answer(503):
            self.refused("cannot fetch the content of")
        with answer(404):
            status, output = self.run_tool()
        self.assertEqual(status, 0, output)
        self.assertIn("not on GitHub, stays a Git LFS pointer: 'data.bin'", output)
        self.assertEqual((self.tree / "source/data.bin").read_text(), pointer(CONTENT))
        patched._unchanged(str(self.tree / "source/src/external/x"),
                           self.git(self.root / "work/darling-x", "ls-tree", "-r", "-z", self.x))

    def test_leaves_an_lfs_pointer_of_an_unknown_form(self):
        commit = self.repository("darling", {"odd.bin": pointer(CONTENT).replace("oid", "ext-0-a sha256:0\noid")})
        self.put(self.host / "media/darlinghq/darling" / commit / "data.bin", CONTENT)
        status, output = self.run_tool(nightly=self.install(commit[:10]))
        self.assertEqual(status, 0, output)
        self.assertIn("Git LFS pointer of an unknown form, stays as it is: 'odd.bin'", output)

    def test_follows_no_redirect_to_another_server(self):
        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(handler):
                if handler.path != "/else":
                    handler.send_response(302)
                    handler.send_header("Location", "/else")
                else:
                    handler.send_response(200)
                    handler.send_header("Content-Length", str(len(CONTENT)))
                handler.end_headers()
                if handler.path == "/else":
                    handler.wfile.write(CONTENT.encode())

            def log_message(self, *_):
                pass
        with http.server.HTTPServer(("127.0.0.1", 0), Handler) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            with mock.patch.object(tool, "MEDIA", f"http://127.0.0.1:{server.server_port}/"):
                self.refused("HTTP Error 302")
            server.shutdown()

    def test_checks_stored_lfs_content_and_the_disk_floor_again(self):
        os.environ["FAKE_FAIL"] = "cmake"
        self.refused("cmake failed")
        del os.environ["FAKE_FAIL"]
        for stored in (self.tree / "lfs").iterdir():
            stored.write_text("damaged")

        def need(tree, size, name, real=tool.Tree.need):
            with mock.patch.object(tool.shutil, "disk_usage", lambda path: mock.Mock(free=0 if name == "fetching data.bin" else 1 << 50)):
                real(tree, size, name)
        with mock.patch.object(tool.Tree, "need", need):
            self.refused("stopped before fetching data.bin")
        self.assertEqual(self.run_tool()[0], 0)
        self.assertEqual((self.tree / "source/data.bin").read_text(), CONTENT)

    def test_finishes_removing_the_git_data_on_a_later_run(self):
        with mock.patch.object(tool.shutil, "rmtree", side_effect=OSError("killed")):
            self.assertEqual(self.run_tool()[0], 1)
        status, output = self.run_tool()
        self.assertIn("already complete", output)
        self.assertEqual(list(self.tree.rglob(".git")) + list(self.tree.glob("history.git")), [])
        (self.tree / "source/.git").mkdir()  # the user's own, made afterwards
        self.assertEqual(self.run_tool()[0], 0)
        self.assertTrue((self.tree / "source/.git").is_dir())

    def test_resumes_in_little_space_once_everything_is_fetched(self):
        os.environ["FAKE_FAIL"] = "cmake"
        self.refused("cmake failed")
        del os.environ["FAKE_FAIL"]
        with mock.patch.object(tool.shutil, "disk_usage", lambda path: mock.Mock(free=1 << 30)):
            status, output = self.run_tool()
        self.assertEqual(status, 0, output)

    def test_says_that_darlinghq_code_is_about_to_run(self):
        os.environ["FAKE_FAIL"] = "cmake"
        status, output = self.run_tool()
        self.assertIn(f"run code from darlinghq at commit {self.commit} with your user rights", output)

    def test_builds_for_the_architecture_of_the_host_only(self):
        with mock.patch.object(tool.platform, "machine", lambda: "riscv64"):
            self.refused("this architecture")
        self.assertFalse(self.tree.exists())
        with mock.patch.object(tool.platform, "machine", lambda: "aarch64"):
            status, output = self.run_tool()
        self.assertEqual(status, 0, output)
        self.assertIn("-DDARLING_ARCHS=arm64", self.calls()[0][1])

    def test_refuses_a_reserve_that_is_no_amount_of_space(self):
        for value in ("nan", "-1", "inf"):
            with self.assertRaises(SystemExit):
                self.run_tool("--reserve-gb", value)
        self.assertFalse(self.tree.exists())

    def test_asks_for_the_build_tools_before_it_downloads(self):
        os.environ["FAKE_VERSION"] = "cmake version 3.23.5"
        self.refused("cmake 3.24 or newer")
        del os.environ["FAKE_VERSION"]
        os.environ["FAKE_NO_VULKAN"] = "no vulkan.h"
        self.refused("Vulkan headers and loader are needed")
        del os.environ["FAKE_NO_VULKAN"]
        tools = self.root / "only-git"
        tools.mkdir()
        os.symlink(shutil.which("git"), tools / "git")
        os.environ["PATH"] = f"{self.root}/bin:{tools}"
        (self.root / "bin/llvm-config").unlink()
        self.refused("llvm-config is needed")
        (self.root / "bin/ninja").unlink()
        self.refused("ninja is needed")
        self.assertFalse((self.tree / "history.git").exists())

    def test_takes_the_commit_only_from_a_matching_record(self):
        self.refused("is not a nightly id", nightly="nightly-20261221-../x")
        self.refused("is not installed", nightly="nightly-20261221-0000000000")
        self.refused("another build", nightly=self.install("1111111111", commit=self.commit[:10]))
        self.assertFalse((self.data / "component-trees").exists())

    def test_refuses_a_commit_that_the_history_does_not_hold(self):
        self.refused("no single commit 0123456789", nightly=self.install("0123456789"))
        self.assertEqual(self.calls(), [])

    def test_leaves_a_directory_that_is_not_its_own(self):
        self.put(self.tree / "source/mine", "keep")
        self.refused("is not empty")
        self.put(self.tree / ".component-tree-nightly-20261221-0000000000", "")
        self.refused("is not empty")
        self.assertEqual((self.tree / "source/mine").read_text(), "keep")
        self.assertEqual(sorted(p.name for p in self.tree.iterdir()),
                         [".component-tree-nightly-20261221-0000000000", "source"])

    def test_one_run_at_a_time(self):
        self.tree.mkdir(parents=True)
        with open(self.tree / f".component-tree-{self.nightly}", "w") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            self.refused("another run")

    def test_stops_under_the_disk_floor(self):
        free = [0]
        with mock.patch.object(tool.shutil, "disk_usage", lambda path: mock.Mock(free=int(free[0] * (1 << 30)))):
            free[0] = 7
            status, output = self.run_tool("--reserve-gb", "4")
            self.assertEqual(status, 1)
            self.assertIn("stopped before starting", output)
            self.assertFalse((self.tree / "history.git").exists())
            # a GiB more than the steps and the default reserve add up to is asked for at the start
            free[0] = 8.5
            # default reserve, which is 4 GiB
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(tool.main([self.nightly, "--data", str(self.data)]), 1)
            self.assertIn("4 GiB are to stay free", err.getvalue())

    def test_checks_the_floor_before_each_large_step(self):
        for step in ("fetching the commit history", "fetching the superproject", "fetching src/external/x",
                     "configuring", "building the linker"):
            def need(tree, size, name, real=tool.Tree.need, step=step):
                with mock.patch.object(tool.shutil, "disk_usage",
                                       lambda path: mock.Mock(free=0 if name.startswith(step) else 1 << 50)):
                    real(tree, size, name)
            with mock.patch.object(tool.Tree, "need", need):
                self.refused(f"stopped before {step}")

    def test_fetches_over_https_only(self):
        with mock.patch.object(tool, "PROTOCOL", "https"):
            self.refused("git failed")

    def test_refuses_a_submodule_directory_that_leads_elsewhere(self):
        os.environ["FAKE_FAIL"] = "cmake"
        self.refused("cmake failed")
        del os.environ["FAKE_FAIL"]
        outside = self.root / "outside"
        outside.mkdir()
        inner = self.tree / "source/src/external/x/deps"
        inner.rename(self.root / "moved")
        inner.symlink_to(outside)
        with mock.patch.object(tool.Tree, "checkout", lambda *args: None):
            self.refused("leads elsewhere")
        self.assertEqual(list(outside.iterdir()), [])

    def test_a_build_that_made_no_tools_is_not_finished(self):
        os.environ["FAKE_NO_TOOLS"] = "1"
        self.refused("did not make")

    def test_compares_the_checked_out_head_with_the_commit(self):
        real = tool.Tree.git

        def git(tree, git_dir, *args, **kwargs):
            out = real(tree, git_dir, *args, **kwargs)
            return b"0" * 40 if args[0] == "rev-parse" else out

        with mock.patch.object(tool.Tree, "git", git):
            self.refused(f"checked out {'0' * 40}, not {self.commit}")

    def test_takes_only_a_full_commit_id_that_starts_with_the_record(self):
        for answer in (self.commit[:12], "0" * 40):
            with mock.patch.object(tool.Tree, "has", lambda *args: answer):
                self.refused("no single commit")

    def test_a_build_that_lacks_a_swift_reexport_is_not_finished(self):
        self.refused("does not re-export libswiftNetwork, as", "-D", "DARLING_REEXPORT_SWIFT_OVERLAYS=OFF")
        with mock.patch.object(tool, "_REEXPORTERS", ("foundation", "AppKit")):
            self.refused("does not re-export libswiftCoreGraphics, libswiftCoreText, as")
        self.assertEqual([call for call in self.calls() if call[0] == "ninja"], [])
        os.environ["FAKE_ELSEWHERE"] = "CoreText"
        self.refused("does not re-export libswiftCoreText, as")
        del os.environ["FAKE_ELSEWHERE"]
        self.assertEqual(self.run_tool("-D", "SWIFT_TOOLCHAIN=OFF")[0], 0)

    @unittest.skipUnless(CMAKE, "cmake is not installed, so the scoping of CMAKE_PROJECT_<name>_INCLUDE is not tried")
    def test_cmake_shows_the_toolchain_as_found_only_in_the_named_projects(self):
        project = self.root / "scoped"
        self.put(project / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.24)\nproject(top NONE)\n"
                 "set(SWIFT_TOOLCHAIN_FOUND FALSE)\nadd_subdirectory(foundation)\nadd_subdirectory(other)\n")
        for name in ("foundation", "other"):
            self.put(project / name / "CMakeLists.txt", f"project({name} NONE)\n"
                     f"file(WRITE ${{CMAKE_BINARY_DIR}}/{name}.seen \"${{SWIFT_TOOLCHAIN_FOUND}}\")\n")
        definitions = tool.Tree.reexport_definitions(mock.Mock(root=str(self.root)))
        done = subprocess.run([CMAKE, "-S", project, "-B", project / "build", *(f"-D{d}" for d in definitions)], text=True,
                              capture_output=True, env={"PATH": "/usr/bin:/bin"})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual([(project / "build" / f"{name}.seen").read_text() for name in ("foundation", "other")], ["TRUE", "FALSE"])

    def test_a_build_without_its_own_linker_is_not_finished(self):
        os.environ["FAKE_NO_LD"] = "1"
        self.refused("names no linker")


if __name__ == "__main__":
    unittest.main()
