import os
import tempfile
import unittest

import fakes
from darling_fix import FixError, nightly, stage, verify

FW = "/System/Library/Frameworks/X.framework"
IMAGE = FW + "/Versions/A/X"


class Verify(unittest.TestCase):
    def test_a_lost_rpath_and_a_lowered_compatibility_version_fail(self):
        with tempfile.TemporaryDirectory() as root:
            old = fakes.put(root + "/old", fakes.macho("/a", rpaths=["/r"], compat=0x20000))
            new = root + "/new"
            for kwargs, failures in (
                    ({"compat": 0x20000}, ["lost LC_RPATH /r"]),
                    ({"rpaths": ["/r"], "compat": 0x10000},
                     ["compatibility version 0x10000 is lower than the nightly's 0x20000"]),
                    ({"rpaths": ["/r"], "compat": 0x30000}, [])):
                fakes.put(new, fakes.macho("/a", **kwargs))
                with self.subTest(kwargs=kwargs):
                    self.assertEqual(verify.compare(old, new)[0], failures)


class Stage(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = temporary.name
        self.nightly, self.tree, self.out = root + "/nightly", root + "/build", root + "/out"
        os.makedirs(self.tree)
        fakes.nightly_file(self.nightly, IMAGE, fakes.macho(IMAGE))
        self.sign = fakes.put(root + "/bin/adhoc-sign", "#!/bin/sh\nprintf signed >> \"$2\"\n")
        os.chmod(self.sign, 0o755)

    def test_a_dylib_inside_a_framework_is_prepended_to_the_library_path(self):
        for guest in (FW + "/Versions/A/Libraries/libG.dylib", "/usr/lib/libP.dylib"):
            built = fakes.put(self.tree + "/built", fakes.macho(guest))
            fakes.nightly_file(self.nightly, guest, fakes.macho(guest))
            out = f"{self.out}-{os.path.basename(guest)}"
            os.makedirs(out + "/work/tmp")
            directory, variable, binary = stage.stage(self.nightly, guest, built, out, self.sign)
            with self.subTest(guest=guest):
                self.assertEqual(variable, "DYLD_LIBRARY_PATH")
                self.assertEqual(binary, f"{directory}/{os.path.basename(guest)}")
                self.assertEqual(os.listdir(directory), [os.path.basename(guest)])

    def test_a_library_name_that_another_library_shares_is_refused_unless_identical(self):
        guest, other = "/usr/lib/libP.dylib", "/usr/lib/native/libP.dylib"
        built = fakes.put(self.tree + "/built", fakes.macho(guest))
        fakes.nightly_file(self.nightly, guest, fakes.macho(guest))
        for number, (install, refused) in enumerate(((guest, False), (other, True))):
            fakes.nightly_file(self.nightly, other, fakes.macho(install))
            out = f"{self.out}-{number}"
            os.makedirs(out + "/work/tmp")
            if refused:
                with self.assertRaisesRegex(FixError, "would also replace " + other):
                    stage.stage(self.nightly, guest, built, out, self.sign)
            else:
                stage.stage(self.nightly, guest, built, out, self.sign)

    def test_the_override_is_not_made_where_a_step_could_prepare_it(self):
        victim = os.path.dirname(self.tree) + "/victim"
        os.mkdir(victim)
        built = fakes.put(self.tree + "/built", fakes.macho(IMAGE))
        os.makedirs(self.out + "/work/tmp")
        os.symlink(victim, self.out + "/override")
        with self.assertRaisesRegex(FixError, "already exists"):
            stage.stage(self.nightly, IMAGE, built, self.out, self.sign)
        self.assertEqual(os.listdir(victim), [])
        for name, make in (("link", lambda p: os.symlink(built, p)), ("fifo", os.mkfifo)):
            make(f"{self.out}/{name}")
            with self.subTest(name), self.assertRaisesRegex(FixError, "no regular file"):
                stage.copy_out(f"{self.out}/{name}", f"{self.out}/{name}.copy")
        os.symlink(self.tree, self.out + "/dir")
        with self.assertRaisesRegex(FixError, "is a link"):
            stage.copy_out(self.out + "/dir/built", self.out + "/x")

    def test_a_link_with_the_same_name_as_the_override(self):
        guest = "/usr/lib/libP.dylib"
        built = fakes.put(self.tree + "/built", fakes.macho(guest))
        fakes.nightly_file(self.nightly, guest, fakes.macho(guest))
        other = fakes.nightly_file(self.nightly, "/usr/lib/libQ.dylib", fakes.macho("/usr/lib/libQ.dylib"))
        link = os.path.dirname(other) + "/native/libP.dylib"
        os.makedirs(os.path.dirname(link))
        for index, (target, refused) in enumerate((("../libP.dylib", False), ("../libQ.dylib", True))):
            if os.path.lexists(link):
                os.unlink(link)
            os.symlink(target, link)
            out = f"{self.out}-{index}"
            os.makedirs(out + "/work/tmp")
            with self.subTest(target):
                if refused:
                    with self.assertRaisesRegex(FixError, "would also replace"):
                        stage.stage(self.nightly, guest, built, out, self.sign)
                else:
                    stage.stage(self.nightly, guest, built, out, self.sign)

    def test_a_dangling_or_absolute_framework_link_is_refused(self):
        framework = nightly.root(self.nightly) + FW
        for index, target in enumerate(("missing", None)):
            out = f"{self.out}-{index}"
            os.makedirs(out + "/work/tmp")
            os.symlink(target or os.path.realpath(out) + "/override/X.framework/Versions/A/X", framework + "/bad")
            built = fakes.put(self.tree + "/built", fakes.macho(IMAGE))
            with self.subTest(target), self.assertRaisesRegex(FixError, "bad leaves it"):
                stage.stage(self.nightly, IMAGE, built, out, self.sign)
            self.assertFalse(os.path.exists(out + "/override"))
            os.unlink(framework + "/bad")

    def test_a_framework_link_that_leaves_the_framework_is_refused(self):
        os.symlink("/etc", nightly.root(self.nightly) + FW + "/escape")
        built = fakes.put(self.tree + "/built", fakes.macho(IMAGE))
        os.makedirs(self.out + "/work/tmp")
        with self.assertRaisesRegex(FixError, "escape leaves it"):
            stage.stage(self.nightly, IMAGE, built, self.out, self.sign)


if __name__ == "__main__":
    unittest.main()
