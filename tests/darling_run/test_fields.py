# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import fields  # noqa: E402


class FieldsTest(unittest.TestCase):
    def test_each_check_returns_its_value_or_names_the_field(self):
        for check, good, bad, more in (
                (fields.mapping, {"a": 1}, {"b": 1}, (("a",),)), (fields.mapping, {}, [], (("a",),)),
                (fields.items, [1], [1, 2], (1,)), (fields.text, "x", "a\x7f", ()), (fields.text, "x", 1, ()),
                (fields.number, 3, True, (0, 5)), (fields.number, 0, 6, (0, 5)), (fields.flag, False, 0, ()),
                (fields.choice, "a", "c", (("a", "b"),)), (fields.name, "a.b", "a..b", ((),)), (fields.name, "a", "-a", ((),))):
            with self.subTest(check=check.__name__, bad=bad):
                self.assertEqual(check(good, "f", *more), good)
                with self.assertRaisesRegex(fields.RequestError, "^f"):
                    check(bad, "f", *more)


if __name__ == "__main__":
    unittest.main()
