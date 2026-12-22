import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest import mock

import fakes
from darling_fix import FixError, build, nightly

FW = "/System/Library/Frameworks/X.framework"
IMAGE = FW + "/Versions/A/X"
CLANG = """#!/usr/bin/python3
import shutil, sys
out = sys.argv[sys.argv.index("-o") + 1]
if "-c" in sys.argv:
    open(out, "w").write("object")
else:
    shutil.copyfile(__file__ + ".linked", out)
"""
SANDBOX = """#!/bin/sh
exec "$@"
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
        fakes.put(self.source + "/x.c", "int a;\n")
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
  LINK_FLAGS = -shared -Wl,-dylib_install_name,{IMAGE}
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


if __name__ == "__main__":
    unittest.main()
