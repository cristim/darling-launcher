import unittest

import fakes  # noqa: F401  (puts tools/ on the path)
from darling_fix import FixError, plan

CC = "/usr/bin/ccache /usr/bin/clang -Iinc -O0 -ggdb -B /tree/misc -MD -MT a.o -MF a.o.d -o a.o -c /s/a.m"


def compile_line(line, obj="a.o"):
    return plan.compile_command(line, obj, "/out/" + obj, "/s", "/tree", "/out")


class Compile(unittest.TestCase):
    def test_outputs_are_redirected_and_optimized(self):
        self.assertEqual(compile_line(CC), ["/usr/bin/clang", "-Iinc", "-B", "/tree/misc", "-MD", "-MT", "a.o", "-MF",
                                            "/out/a.o.d", "-o", "/out/a.o", "-c", "/s/a.m", "-O2", "-g"])
        argv = compile_line(f"{CC} -I/usr/lib/dbus-1.0/include -Xarch_arm64 -DCONF=1")
        self.assertIn("-Xarch_arm64 -DCONF=1", " ".join(argv))
        compile_line(f"{CC} -isystem /usr/lib/clang/23/include -I/usr/include/x -include config.h -D X=-1")

    def test_anything_not_known_to_be_safe_is_refused(self):
        for extra in ("-save-temps", "-save-stats=cwd", "--serialize-diagnostics x", "-MJ x", "@flags", "-o/tmp/x",
                      "-MF/x", "--output=/x", "-Xclang -O0", "-Xclang -stats-file=/x", "-Xclang -load",
                      "-mllvm -info-output-file=/x", "-fplugin=/x.so", "-Wl,-map,/x", "-Wp,-MD,/x", "-Wa,-o,/x",
                      "-DX=-O0", "> /x", "; rm x", "&& true", "-ftime-trace", "-fprofile-generate", "-gsplit-dwarf",
                      "--config=/x", "-x ir", "/s/extra.c", "'unbalanced", "-o a.o", "-MF a.o.d", "-c /s/b.m",
                      # a value that is a response file or turns into an option when another one is dropped
                      "-I @/tmp/f", "-D @x", "-I@x", "-D -O0 -include -fplugin=/x.so", "-I -I", "-D", "-MT -MJ",
                      "-Xarch_arm64 -O0", "-Xarch_arm64 -Os", "-Xarch_arm64 -I/etc", "-Xarch_arm64 -fplugin=/x.so",
                      "-Xarch_arm64 -o x", "-Xarch_arm64 -Xarch_arm64", "-Xarch_arm64 /s/x.c", "-Xarch_x86_64 -DX",
                      "-Xarch_arm64", "-I=/etc", "-isystem =/etc", "-Wl", "-Wp", "-I/usr/lib/dbus-1.0",
                      # programs and reads outside the trees
                      "-B /elsewhere", "-fuse-ld=/elsewhere/ld", "-isysroot /Volumes/X", "-include /etc/passwd",
                      "-include ../../etc/passwd", "-I/home", "-imacros /etc/x", "-iquote /", "-idirafter /etc",
                      "-F /etc", "-isystem /etc"):
            with self.subTest(extra=extra), self.assertRaises(FixError):
                compile_line(f"{CC} {extra}")
        for compiler in ("/s/bin/clang", "/tree/clang", "/out/work/clang", "./clang"):
            with self.subTest(compiler), self.assertRaisesRegex(FixError, "can be edited"):
                compile_line(CC.replace("/usr/bin/ccache /usr/bin/clang", compiler))
        with self.assertRaisesRegex(FixError, "not a clang"):
            compile_line("/usr/bin/touch -o a.o -c /s/a.m")
        with self.assertRaisesRegex(FixError, "does not compile"):
            compile_line(CC, "b.o")
        with self.assertRaisesRegex(FixError, "outside the source"):
            compile_line(CC.replace("/s/a.m", "/etc/a.m"))


if __name__ == "__main__":
    unittest.main()
