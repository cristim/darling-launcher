import os
import tempfile
import unittest

import fakes
from darling_fix import FixError, nightly, policy

CT = "/System/Library/Frameworks/CoreText.framework/Versions/A/CoreText"


class Policy(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = temporary.name

    def add(self, guest, **kwargs):
        fakes.nightly_file(self.root, guest, fakes.macho(guest, **kwargs))

    def refused(self, image, message):
        with self.assertRaisesRegex(FixError, message):
            policy.check(self.root, image)

    def test_each_refusal_has_its_own_message(self):
        for image, message in (
                ("/usr/bin/darlingserver", "host server"), ("/usr/libexec/mldr", "Mach-O loader"),
                ("/usr/libexec/mldr32", "Mach-O loader"), ("/System/Volumes/Data/usr/lib/libz.dylib", "mounted volume"),
                ("/System/Library/dyld/dyld_shared_cache_arm64e", "shared cache or cryptex"),
                ("/usr/local/bin/darling", "darling launcher"), ("/usr/lib/dyld", "dyld loads"),
                ("/usr/lib/libSystem.B.dylib", "libSystem is needed"), ("/usr/lib/libSystem.dylib", "is needed"),
                ("/usr/lib/system/libsystem_c.dylib", "part of libSystem"),
                ("/Applications/X.app/Contents/MacOS/X", "bundled with an application"),
                ("/Volumes/Macintosh HD/usr/lib/libz.dylib", "mounted volume"),
                ("/System/Cryptexes/OS/usr/lib/libz.dylib", "shared cache or cryptex"),
                ("/usr/lib/../lib/libz.dylib", "normalized"), ("/usr/lib/libz.dylib", "absent from the nightly")):
            with self.subTest(image=image):
                self.refused(image, message)

    def test_arm64e_is_refused(self):
        self.add("/usr/lib/libe.dylib", subtype=0x80000002)
        self.refused("/usr/lib/libe.dylib", "arm64e")

    def test_symlinks_resolve_inside_the_nightly_and_are_checked_again(self):
        self.add(CT)
        framework = nightly.root(self.root) + CT.rsplit("/", 3)[0]
        os.symlink("A", framework + "/Versions/Current")
        os.symlink("Versions/Current/CoreText", framework + "/CoreText")
        self.assertEqual(policy.check(self.root, CT.split("/Versions")[0] + "/CoreText"), CT)
        self.add("/usr/lib/libSystem.B.dylib")
        os.symlink("/usr/lib/libSystem.B.dylib", nightly.root(self.root) + "/usr/lib/libalias.dylib")
        self.refused("/usr/lib/libalias.dylib", "libSystem is needed")


if __name__ == "__main__":
    unittest.main()
