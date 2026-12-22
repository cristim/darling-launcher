import tempfile
import unittest

import fakes
from darling_fix import FixError, link, nightly, plan


class Link(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.nightly, self.build = temporary.name + "/n", temporary.name + "/b"
        for name, reexports in (("/usr/lib/libA.dylib", ["/usr/lib/libB.dylib"]),
                                ("/usr/lib/libB.dylib", ["/usr/lib/libC.dylib"]), ("/usr/lib/libC.dylib", []),
                                ("/usr/lib/libD.dylib", [])):
            fakes.nightly_file(self.nightly, name, fakes.macho(name, reexports=reexports))
        self.linker = link.Linker(self.nightly, temporary.name + "/s", self.build,
                                  temporary.name + "/o", {"d/libD_arm64": "/usr/lib/libD.dylib"},
                                  {"o/a.o": "/out/a.o"})

    def host(self, name):
        return f"{nightly.root(self.nightly)}/usr/lib/lib{name}.dylib"

    def link(self, extra="", tail="&& cd d && /t/adhoc-sign x"):
        line = (f": && /usr/bin/clang -O0 -arch arm64 -Wl,-dylib_file,/usr/lib/libA.dylib:a/libA.dylib "
                f"-Wl,-dylib_file,/usr/lib/gone.dylib:a/gone -B {self.build}/ld -o x/X o/a.o a/libA.dylib d/libD_arm64 "
                f"-Wl,-rpath-link,{self.build}/q -Wl,-reexport_library,d/libD_arm64 {extra} {tail}")
        return self.linker.command(line, "x/X", "/out/X")

    def test_every_library_comes_from_the_nightly_with_the_reexport_closure(self):
        argv, dropped = self.link()
        a, b, c, d = map(self.host, "ABCD")
        self.assertEqual(argv, [
            "/usr/bin/clang", "-arch", "arm64", f"-Wl,-dylib_file,/usr/lib/libA.dylib:{a}", "-B", f"{self.build}/ld", "-o",
            "/out/X", "/out/a.o", a, d, f"-Wl,-reexport_library,{d}", "-O2", "-g",
            f"-Wl,-dylib_file,/usr/lib/libB.dylib:{b}", f"-Wl,-dylib_file,/usr/lib/libC.dylib:{c}"])
        self.assertEqual(dropped, ["/usr/lib/gone.dylib"])

    def test_inputs_that_do_not_come_from_the_nightly_are_refused(self):
        for extra in ("a/libother.dylib", "o/other.o", "a/static.a", "-lz", "-needed-lz", "-framework AppKit",
                      "-Wl,-reexport-lz", "-Wl,-upward_library,q/lib", "-Wl,a/libother.dylib", "-Wl,-force_load,q/x.a",
                      "-Wl,-filelist,q/list", "-Wl,-weak_framework,AppKit", "-Wl,-hidden-lz",
                      "-Wl,-exported_symbols_list,/etc/passwd", "-Wl,-sectcreate,__T,__x,/etc/passwd",
                      "-Wl,-map,/x", "-Wl,-o,/x", "-Wl,-dylib_file,nocolon", "-Wl,-current_version",
                      "-I -I q/evil.dylib", "-x c -MD -MF /victim", "-x c", "-c /s/a.c", "-MD", "-MF /victim",
                      "-Iinc", "-Xarch_arm64 -Wl,-init", "-Xarch_x86_64 -Wl,-dead_strip", "-Wl",
                      "-Wl,-alias,_a,@/tmp/f", "@/tmp/f"):
            with self.subTest(extra=extra), self.assertRaisesRegex(FixError, "refused"):
                self.link(extra, tail="")
        with self.assertRaisesRegex(FixError, "post-link step"):
            self.link(tail="&& /usr/bin/install_name_tool -id y x/X")
        with self.assertRaisesRegex(FixError, "does not link"):
            self.linker.command("/usr/bin/clang -o x/Y", "x/X", "/out/X")

    def test_a_value_slot_cannot_hide_an_input_from_the_checks(self):
        for extra in ("-Wl,-init d/libD_arm64 -Wl,q/evil.dylib", "-Xarch_x86_64 -Wl,-init -Wl,q/evil.dylib",
                      "-Wl,-init o/a.o -Wl,-lz", "-D -Wl,-init -Wl,q/evil.dylib",
                      "-Wl,-dylib_file -Wl,/usr/lib/gone:q", "-Wl,-rpath-link,a -Wl,q/x.dylib",
                      "-exported_symbols_list /etc/passwd"):
            with self.subTest(extra=extra), self.assertRaisesRegex(FixError, "refused"):
                self.link(extra, tail="")
        with self.assertRaisesRegex(FixError, "can be edited"):
            plan.compile_command(f"{self.build}/clang -o a.o -c a.c", "a.o", "/out/a.o", "/s", self.build, "/out")

    def test_allowed_linker_options_keep_their_values_across_arguments(self):
        argv, _ = self.link("-Wl,-exported_symbols_list -Wl,list -Xarch_arm64 -Wl,-reexported_symbols_list,list -Wl,-alias,_a,_b -D X -include c.h -L/x")
        self.assertFalse({"-D", "-include", "-L/x"} & set(argv))
        self.assertIn("-Wl,list", argv)
        self.assertIn("-Xarch_arm64 -Wl,-reexported_symbols_list,list", " ".join(argv))
        self.assertIn("-Wl,-alias,_a,_b", argv)

    def test_loader_relative_reexports_and_cycles(self):
        for name, child in (("A", "@loader_path/libB.dylib"), ("B", "/usr/lib/libA.dylib")):
            fakes.nightly_file(self.nightly, f"/usr/lib/lib{name}.dylib",
                               fakes.macho(f"/usr/lib/lib{name}.dylib", reexports=[child]))
        argv, _ = self.link()
        self.assertEqual(argv[-1], f"-Wl,-dylib_file,@loader_path/libB.dylib:{self.host('B')}")

    def test_a_missing_reexport_is_an_error(self):
        fakes.nightly_file(self.nightly, "/usr/lib/libC.dylib",
                           fakes.macho("/usr/lib/libC.dylib", reexports=["/usr/lib/libGone.dylib"]))
        with self.assertRaisesRegex(FixError, "no /usr/lib/libGone.dylib"):
            self.link()


if __name__ == "__main__":
    unittest.main()
