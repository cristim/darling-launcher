import hashlib
import json
import os
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest import mock

import fakes
from darling_fix import FixError, build, nightly, sandbox as contract

FW = "/System/Library/Frameworks/X.framework"
IMAGE = FW + "/Versions/A/X"
CLANG = """#!/usr/bin/python3
import json, os, re, shutil, sys
out = sys.argv[sys.argv.index("-o") + 1]
if "-c" in sys.argv:
    shown = json.loads(os.environ.get("FAKE_OVERLAYS", "{}"))
    read = [sys.argv[sys.argv.index("-c") + 1]]
    text = ""
    for path in read:
        content = open(shown.get(path, path)).read()
        read += [os.path.join(os.path.dirname(path), n) for n in re.findall('#include "(.*)"', content)]
        text += content
    open(out, "w").write(text)
    if "-MF" in sys.argv:
        names = (p.replace(" ", "\\\\ ") for p in read)
        open(sys.argv[sys.argv.index("-MF") + 1], "w").write("o: " + " \\\\\\n ".join(names))
else:
    shutil.copyfile(__file__ + ".linked", out)
"""
SANDBOX = """#!/usr/bin/python3
import json, os, sys
at = sys.argv.index("--") if "--" in sys.argv else 0
if at:
    os.environ["FAKE_OVERLAYS"] = json.dumps(dict(a.split("=", 1) for a in sys.argv[1:at]))
os.execv(sys.argv[at + 1], sys.argv[at + 1:])
"""


def digest(*trees):
    seen = []
    for tree in trees:
        for current, directories, files in os.walk(tree):
            for name in sorted(directories + files):
                path = os.path.join(current, name)
                data = os.readlink(path).encode() if os.path.islink(path) else b""
                if not data and os.path.isfile(path):
                    with open(path, "rb") as stream:
                        data = stream.read()
                seen.append((path, hashlib.sha256(data).hexdigest()))
    return sorted(seen)


@unittest.skipUnless(shutil.which("ninja"), "ninja is not installed")
class Build(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = temporary.name
        self.nightly, self.source, self.tree, self.out = (f"{root}/{n}" for n in ("nightly", "src", "build", "out"))
        fakes.nightly_file(self.nightly, IMAGE, fakes.macho(IMAGE, reexports=[], exports=["_a", "_b"]))
        framework = nightly.root(self.nightly) + FW
        fakes.put(framework + "/Versions/A/Resources/Info.plist", "plist")
        os.symlink("A", framework + "/Versions/Current")
        os.symlink("Versions/Current/X", framework + "/X")
        fakes.put(self.source + "/.gitmodules", "")
        fakes.put(self.source + "/.git/config", "[core]\n")
        fakes.put(self.source + "/x.c", '#include "a b.h"\nint a;\n')
        fakes.put(self.source + "/a b.h", "int h;\n")
        fakes.put(self.source + "/x.exp", "_a\n")
        fakes.put(self.source + "/unused.h", "int u;\n")
        self.patches = root + "/patches"
        self.clang = fakes.put(root + "/bin/clang", CLANG)
        self.sign = fakes.put(root + "/bin/adhoc-sign", "#!/bin/sh\nprintf signed >> \"$2\"\n")
        os.chmod(self.clang, 0o755)
        os.chmod(self.sign, 0o755)
        self.sandbox = fakes.put(root + "/bin/sandbox", SANDBOX)
        os.chmod(self.sandbox, 0o755)
        probe = mock.patch("darling_fix.sandbox.check")
        self.probe = probe.start()
        self.addCleanup(probe.stop)
        self.links(exports=["_a", "_b"])
        fakes.put(self.tree + "/build.ninja", f"""rule C_COMPILER__x
  command = {self.clang} -O0 -o $out -c $in
rule C_SHARED_LIBRARY_LINKER__x
  command = : && {self.clang} $LINK_FLAGS -o $out $in && cd d && {self.sign} $out
build x.o: C_COMPILER__x {self.source}/x.c
build lib/X: C_SHARED_LIBRARY_LINKER__x x.o
  LINK_FLAGS = -shared -Wl,-dylib_install_name,{IMAGE} -Wl,-exported_symbols_list,{self.source}/x.exp
""")

    def links(self, **kwargs):
        fakes.put(self.clang + ".linked", fakes.macho(IMAGE, **kwargs))

    def run_build(self, **kwargs):
        kwargs.setdefault("sandbox", [self.sandbox])
        return build.build(self.nightly, self.source, self.tree, IMAGE, self.out, adhoc_sign=self.sign, **kwargs)

    def test_stages_a_signed_override_and_touches_no_input(self):
        before = digest(self.nightly, self.source, self.tree)
        spawned, popen = [], subprocess.Popen
        with mock.patch("subprocess.Popen", lambda argv, **kw: spawned.append(argv) or popen(argv, **kw)):
            result = self.run_build()
        # no git or any other tool that could fetch into or configure a clone, and no file of an input changes
        # ninja only reads build.ninja; every step that handles agent-edited input runs under the sandbox
        self.assertEqual([[os.path.basename(t) for t in a[:2]] for a in spawned],
                         [["ninja", "-t"], ["sandbox", "clang"], ["sandbox", "clang"], ["sandbox", "adhoc-sign"]])
        self.assertEqual(digest(self.nightly, self.source, self.tree), before)
        self.assertEqual(result["status"], "unverified")
        directory = self.out + "/override"
        self.assertEqual(result["prepend"], {"DYLD_FRAMEWORK_PATH": directory})
        self.assertEqual(os.readlink(directory + "/X.framework/X"), "Versions/Current/X")
        self.assertTrue(os.path.isfile(directory + "/X.framework/Versions/Current/Resources/Info.plist"))
        with open(directory + "/X.framework/X", "rb") as stream:
            self.assertTrue(stream.read().endswith(b"signed"))
        with open(self.out + "/result.json") as stream:
            self.assertEqual(json.load(stream), result)

    def test_a_library_with_swift_code_is_refused_before_any_work(self):
        data = fakes.macho(IMAGE, loads=["/usr/lib/swift/libswiftCore.dylib"])
        fakes.nightly_file(self.nightly, IMAGE, data)
        with self.assertRaisesRegex(FixError, "contains Swift code, which cannot be rebuilt yet"):
            self.run_build()
        self.assertFalse(os.path.exists(self.out))

    def test_a_lost_export_and_reexport_fail_by_name_and_nothing_is_staged(self):
        fakes.nightly_file(self.nightly, IMAGE, fakes.macho(IMAGE, reexports=["/usr/lib/libR.dylib"],
                                                            exports=["_a", "_b"]))
        self.links(exports=["_a"])
        with self.assertRaisesRegex(FixError, "LC_REEXPORT_DYLIB /usr/lib/libR.dylib\nlost export _b"):
            self.run_build()
        self.assertFalse(os.path.exists(self.out + "/override"))

    def test_the_policy_and_every_comparison_apply(self):
        with self.assertRaisesRegex(FixError, "libSystem is needed"):
            build.build(self.nightly, self.source, self.tree, "/usr/lib/libSystem.B.dylib", self.out, [self.sandbox])
        good = {"exports": ["_a", "_b"]}
        for change, nightly_side, message in (
                ({}, {"loads": ["/usr/lib/libL.dylib"]}, "lost LC_LOAD_DYLIB /usr/lib/libL.dylib"),
                ({"subtype": 1}, {}, "subtype or file type"), ({"cputype": 7}, {}, "architecture differs")):
            fakes.nightly_file(self.nightly, IMAGE, fakes.macho(IMAGE, **good, **nightly_side))
            self.links(**good, **change)
            self.out = f"{self.out}-next"
            with self.subTest(message=message), self.assertRaisesRegex(FixError, message):
                self.run_build()
        fakes.put(self.clang + ".linked", fakes.macho("/usr/lib/other", **good))
        self.out = f"{self.out}-next"
        with self.assertRaisesRegex(FixError, "install name is /usr/lib/other"):
            self.run_build()

    def test_a_universal_or_symlinked_link_output_is_refused(self):
        thin = fakes.macho(IMAGE, exports=["_a", "_b"])
        header = struct.pack(">IIIIIIIIIIII", 0xCAFEBABE, 2, fakes.ARM64, 0, 64, len(thin), 0, 7, 0, 64, len(thin), 0)
        fakes.put(self.clang + ".linked", header.ljust(64, b"\0") + thin)
        with self.assertRaisesRegex(FixError, "universal"):
            self.run_build()
        fakes.put(self.clang, CLANG.replace("shutil.copyfile(__file__ + \".linked\", out)",
                                            "import os; os.symlink(__file__ + \".linked\", out)"))
        self.out += "-link"
        with self.assertRaisesRegex(FixError, "no regular file"):
            self.run_build()

    def test_the_sandbox_is_probed_before_any_step(self):
        self.probe.side_effect = FixError("refused the sandbox: no")
        with self.assertRaisesRegex(FixError, "refused the sandbox"):
            self.run_build(sandbox=lambda read_only, work: [self.sandbox, *read_only, work])
        prefix, work, read_only, _ = self.probe.call_args.args
        out = os.path.realpath(self.out)
        self.assertEqual((work, read_only), (out + "/work", [os.path.realpath(p) for p in (
            self.nightly, self.source, self.tree, self.out)]))
        self.assertEqual(prefix, [self.sandbox, *read_only, work])
        self.assertEqual(os.listdir(out + "/work/obj"), [])

    def test_what_is_staged_is_compared_again_and_a_failure_leaves_nothing(self):
        for index, broken in enumerate((b"not mach-o", fakes.macho(IMAGE, exports=["_a"]))):
            fakes.put(self.sign + ".result", broken)
            fakes.put(self.sign, f"#!/bin/sh\ncp {self.sign}.result \"$2\"\n")
            self.out += f"-{index}"
            with self.subTest(index), self.assertRaises(FixError):
                self.run_build()
            self.assertFalse(os.path.exists(self.out + "/override"))

    def test_tools_and_trees_that_can_be_edited_are_refused(self):
        for keyword in ("ninja", "adhoc_sign"):
            arguments = {"adhoc_sign": self.sign, "sandbox": [self.sandbox], keyword: self.source + "/tool"}
            self.out += "-next"
            with self.subTest(keyword), self.assertRaisesRegex(FixError, "can be edited"):
                build.build(self.nightly, self.source, self.tree, IMAGE, self.out, **arguments)
        with self.assertRaisesRegex(FixError, "inside the source tree"):
            build.build(self.nightly, os.path.dirname(self.tree), self.tree, IMAGE, self.out + "-x", [self.sandbox])

    def test_another_file_type_is_refused(self):
        self.links(exports=["_a", "_b"], filetype=8)
        with self.assertRaisesRegex(FixError, "subtype or file type"):
            self.run_build()

    def test_needs_a_sandbox_or_the_explicit_flag(self):
        with self.assertRaisesRegex(FixError, "sandbox"):
            self.run_build(sandbox=[])
        self.assertFalse(os.path.exists(self.out))
        self.assertEqual(self.run_build(sandbox=[], unedited_source=True)["status"], "unverified")

    def test_the_output_may_not_overlap_an_input_or_hold_files(self):
        for out in (self.tree + "/o", os.path.dirname(self.tree), self.source):
            self.out = out
            with self.subTest(out=out), self.assertRaisesRegex(FixError, "overlaps"):
                self.run_build()
        self.out = os.path.dirname(self.clang)
        with self.assertRaisesRegex(FixError, "not empty"):
            self.run_build()

    def patch(self, *names):
        return {n: fakes.put(f"{self.patches}/{n}", pathlib.Path(self.source, n).read_text() + "patched\n")
                for n in names}

    def patched(self, overlays, changed=None):
        def sandbox(read_only, work, shown):
            return [self.sandbox, *(f"{t}={h}" for t, h in shown.items()), "--"]

        self.out += "-next"
        return self.run_build(sandbox=sandbox, overlays=overlays, changed=list(overlays) if changed is None else changed)

    def test_a_patch_is_compiled_from_its_overlay_and_has_to_be_read_by_the_build(self):
        before = digest(self.source)
        for names in (["x.c"], ["a b.h"], ["x.exp"], ["x.c", "x.exp"]):
            with self.subTest(names=names):
                self.assertEqual(self.patched(self.patch(*names))["status"], "unverified")
        overlays = self.patch("x.c")
        self.patched(overlays)
        with open(self.out + "/work/obj/0000-x.o") as stream:
            self.assertIn("patched", stream.read())
        self.assertEqual(self.probe.call_args.kwargs["overlays"],
                         {os.path.realpath(self.source) + "/x.c": os.path.realpath(overlays["x.c"])})
        with self.assertRaisesRegex(FixError, "not part of this library's build: unused.h"):
            self.patched(self.patch("x.c", "unused.h"))
        self.assertFalse(os.path.exists(self.out + "/override"))
        self.assertEqual(digest(self.source), before)

    def test_added_deleted_renamed_and_linked_files_are_refused(self):
        good = self.patch("x.c")["x.c"]
        os.symlink(good, self.patches + "/link")
        for overlays, changed, message in (
                ({"x.c": good}, ["x.c", "gone.h"], "every changed file"),
                ({"x.c": good, "unused.h": good}, ["x.c"], "every changed file"),
                ({"new.c": good}, None, "in the source tree"),
                ({"../build/build.ninja": good}, None, "in the source tree"),
                ({"x.c": self.patches + "/link"}, None, "refused the overlay"),
                ({"x.c": self.patches + "/missing"}, None, "refused the overlay")):
            with self.subTest(changed=changed, message=message), self.assertRaisesRegex(FixError, message):
                self.patched(overlays, changed)
            self.assertFalse(os.path.exists(self.out))
        with self.assertRaisesRegex(FixError, "sandbox"):
            self.run_build(sandbox=[], unedited_source=True, overlays={"x.c": good}, changed=["x.c"])

    def test_a_missing_dependency_file_is_refused(self):
        fakes.put(self.clang, CLANG.replace('if "-MF" in sys.argv:', "if False:"))
        with self.assertRaisesRegex(FixError, "refused the dependency file"):
            self.patched(self.patch("x.c"))


def bwrap_works():
    try:
        return subprocess.run(["bwrap", "--unshare-all", "--ro-bind", "/", "/", "true"],
                              capture_output=True, timeout=30).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


# the host's clang, for real dependency files; the link is faked, as its output has to be Mach-O
BOXED_CLANG = """#!/bin/sh
for a; do [ "$a" = -c ] && exec /usr/bin/clang "$@"; done
while [ "$1" != -o ]; do shift; done
cp "$0.linked" "$2"
"""


@unittest.skipUnless(shutil.which("ninja") and os.path.exists("/usr/bin/clang") and bwrap_works(),
                     "needs ninja, clang and a usable bwrap")
class Confined(unittest.TestCase):
    def test_bwrap_compiles_the_overlay_and_real_dependency_files_are_understood(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = os.path.realpath(temporary.name)
        nightly_dir, source, tree, out = (f"{root}/{n}" for n in ("nightly", "s r#c", "build", "out"))
        fakes.nightly_file(nightly_dir, IMAGE, fakes.macho(IMAGE, exports=["_a"]))
        fakes.put(nightly.root(nightly_dir) + FW + "/Versions/A/Resources/Info.plist", "plist")
        # the tools live in the nightly because the sandbox shows nothing but the build's inputs
        clang = fakes.put(nightly_dir + "/bin/clang", BOXED_CLANG)
        sign = fakes.put(nightly_dir + "/bin/adhoc-sign", "#!/bin/sh\ntrue\n")
        os.chmod(clang, 0o755)
        os.chmod(sign, 0o755)
        fakes.put(clang + ".linked", fakes.macho(IMAGE, exports=["_a"]))
        fakes.put(source + "/.gitmodules", "")
        fakes.put(source + "/x.c", '#include <h $.h>\nint a;\n')
        header = fakes.put(source + "/sys/h $.h", "int h;\n")
        fakes.put(tree + "/build.ninja", f"""rule C_COMPILER__x
  command = {clang} -MMD -isystem '{source}/sys' -o $out -c '{source}/x.c'
rule C_SHARED_LIBRARY_LINKER__x
  command = {clang} $LINK_FLAGS -o $out $in
build x.o: C_COMPILER__x {source.replace(" ", "$ ")}/x.c
build lib/X: C_SHARED_LIBRARY_LINKER__x x.o
  LINK_FLAGS = -shared -Wl,-dylib_install_name,{IMAGE}
""")
        patched = fakes.put(root + "/patched.h", "int h;\nint from_the_overlay;\n")
        result = build.build(nightly_dir, source, tree, IMAGE, out, contract.bubblewrap, adhoc_sign=sign,
                             overlays={"sys/h $.h": patched}, changed=["sys/h $.h"])
        self.assertEqual(result["status"], "unverified")
        with open(out + "/work/obj/0000-x.o", "rb") as stream:
            self.assertIn(b"from_the_overlay", stream.read())
        with open(header) as stream:
            self.assertEqual(stream.read(), "int h;\n")


if __name__ == "__main__":
    unittest.main()
