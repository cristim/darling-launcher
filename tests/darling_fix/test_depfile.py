import os
import tempfile
import unittest
from unittest import mock

import fakes
from darling_fix import FixError, depfile


class Depfile(unittest.TestCase):
    def read(self, data):
        with tempfile.TemporaryDirectory() as root:
            return depfile.read(fakes.put(root + "/x.d", data), "/base")

    def test_escapes_continuations_and_relative_names(self):
        text = "out/a\\ b.o x.o: a\\ b.h ../up/c.h \\\n  d\\#.h e$$.h \\\r\n f\\\\\\ g.h h\\i.h /abs/./j.h\n\nk.h:\n"
        self.assertEqual(self.read(text), {"/base/a b.h", "/up/c.h", "/base/d#.h", "/base/e$.h", "/base/f\\ g.h",
                                           "/base/h\\i.h", "/abs/j.h"})

    def test_what_is_not_a_small_rule_file_is_refused(self):
        for data, message in (("x" * 100, "not a rule"), (b"o: a\0b", "not text"), ("o: " + "a" * 5000, "too long")):
            with self.subTest(message=message), self.assertRaisesRegex(FixError, message):
                self.read(data)
        with mock.patch.object(depfile, "LIMIT", 10), self.assertRaisesRegex(FixError, "too large"):
            self.read("o: " + "a " * 10)
        with tempfile.TemporaryDirectory() as root:
            real = fakes.put(root + "/real.d", "o: a")
            os.symlink(real, root + "/link.d")
            os.mkfifo(root + "/fifo.d")
            for name in ("none.d", "link.d", "fifo.d"):
                with self.subTest(name=name), self.assertRaisesRegex(FixError, "refused the dependency file"):
                    depfile.read(f"{root}/{name}", "/base")


if __name__ == "__main__":
    unittest.main()
