import tempfile
import unittest

import fakes
from darling_fix import FixError, mapping

GITMODULES = """[submodule "a"]
\tpath = src/external/cocotron
\turl = ../darling-cocotron.git
[submodule "b"]
\tpath = src/external
\turl = https://github.com/someone/outer.git
"""


def link(output, install, objects):
    return (f"build {output} | ${{cmake_ninja_workdir}}{output}: C_SHARED_LIBRARY_LINKER__x_Debug {objects} | dep || o\n"
            f"  LINK_FLAGS = -shared -Wl,-dylib_install_name,{install}  -Wl,-x\n")


class Mapping(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.source = temporary.name + "/src"
        self.build = temporary.name + "/build"
        fakes.put(self.source + "/.gitmodules", GITMODULES)

    def index(self, *sources, extra=""):
        text = "".join(f"build o{i}.o: C_COMPILER__x_Debug {s.replace(' ', '$ ')} || d\n  FLAGS = -O0\n"
                       for i, s in enumerate(sources))
        objects = " ".join(f"o{i}.o" for i in range(len(sources)))
        fakes.put(self.build + "/build.ninja", text + link("lib/A_arm64", "/usr/lib/A", "$\n    " + objects) + extra)
        return mapping.Index(self.build)

    def test_a_swift_overlay_is_not_rebuilt_from_its_placeholder(self):
        name = "/usr/lib/swift/libswiftA.dylib"
        index = self.index(extra=link("sub/libswiftA_placeholder.dylib", name, "o0.o"))
        with self.assertRaisesRegex(FixError, "only an empty placeholder"):
            index.find(name)
        # the framework that re-exports it still resolves the placeholder to the nightly's overlay
        self.assertEqual(index.outputs["sub/libswiftA_placeholder.dylib"], name)
        overlay = link("lib/libswiftA.dylib", name, "o0.o") + link("sub/libswiftA_placeholder.dylib", name, "o0.o")
        self.assertEqual(self.index(extra=overlay).find(name).output, "lib/libswiftA.dylib")

    def test_target_sources_and_owning_repositories(self):
        index = self.index(self.source + "/src/external/cocotron/T/a b.m", self.source + "/src/external/o.c",
                           self.source + "/src/x.c", self.build + "/gen.c",
                           extra=link("lib/A_firstpass.dylib", "/usr/lib/A", "o0.o"))
        target = index.find("/usr/lib/A")
        self.assertEqual(target.output, "lib/A_arm64")
        repos, generated = mapping.owners(index, target, self.source, self.build)
        self.assertEqual(repos, {"darlinghq/darling-cocotron": ["src/external/cocotron/T/a b.m"],
                                 "someone/outer": ["src/external/o.c"], "darlinghq/darling": ["src/x.c"]})
        self.assertEqual(generated, ["gen.c"])

    def test_placeholders_and_universal_files_are_libraries_but_not_targets(self):
        lipo = "build lib/A.lipo-stamp lib/A | x: CUSTOM_COMMAND lib/A_arm64 tools/lipo || y\n"
        index = self.index(self.source + "/x.c", extra=link("lib/A_firstpass", "/usr/lib/A", "o0.o") + lipo)
        self.assertEqual(index.outputs, {o: "/usr/lib/A" for o in ("lib/A_arm64", "lib/A_firstpass", "lib/A")})
        self.assertEqual([t.output for t in index.targets["/usr/lib/A"]], ["lib/A_arm64"])

    def test_submodule_urls_cannot_name_a_parent_directory(self):
        for url in ("../..", "../.", "https://github.com/../x"):
            fakes.put(self.source + "/.gitmodules", f'[submodule "a"]\n\tpath = d\n\turl = {url}\n')
            index = self.index(self.source + "/d/x.c")
            with self.subTest(url=url), self.assertRaisesRegex(FixError, "cannot tell"):
                mapping.owners(index, index.find("/usr/lib/A"), self.source, self.build)

    def test_zero_or_several_targets_are_listed(self):
        index = self.index(self.source + "/x.c", extra=link("lib/B", "/usr/lib/A", "o0.o"))
        with self.assertRaisesRegex(FixError, "found 2: lib/A_arm64, lib/B"):
            index.find("/usr/lib/A")
        with self.assertRaisesRegex(FixError, "found 0: none"):
            index.find("/usr/lib/missing")

    def test_a_source_outside_both_trees_is_refused(self):
        index = self.index("/etc/x.c")
        with self.assertRaisesRegex(FixError, "outside"):
            mapping.owners(index, index.find("/usr/lib/A"), self.source, self.build)


if __name__ == "__main__":
    unittest.main()
