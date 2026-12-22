# SPDX-License-Identifier: GPL-3.0-or-later
"""The manifest reader against a file the C++ code wrote."""
import hashlib
from pathlib import Path
import sys
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import manifest  # noqa: E402

# Manifest::save of a scan of the tree test_manifest.py builds, with the uid, times and inodes of that run.
CPP_MANIFEST = HERE.parent / "fixtures/written-by-cpp.manifest"
CPP_DIGEST = "49fa6cef31a0244d8c0288d61e8abcde429426b197a3f49f7d971d343d68c437"  # the receipt C++ wrote beside it


class FormatTest(unittest.TestCase):
    def test_the_shipped_digest_is_the_one_cpp_recorded(self):
        entries = manifest.load(str(CPP_MANIFEST))
        self.assertEqual(len(entries), 15)
        self.assertIn(b'usr/lib/n\xff\n%"\\ +x', entries)
        self.assertEqual(entries[b"usr/link"].target, b"../\xfe target")
        self.assertEqual(entries[b"top"].overlay, {b"redirect": b"/o\xffld"})
        self.assertEqual(hashlib.sha256(b"".join(map(manifest.shipped, entries.values()))).hexdigest(), CPP_DIGEST)

    def test_the_shipped_form_of_the_fields_no_installer_writes(self):
        entry = manifest.Entry(b"a", 0o20000, rdev=259, extra={"class": "library", "needed_by": ["App.app"]})
        self.assertEqual(manifest.shipped(entry), b'{"class":"library","ctime":0,"inode":0,"mode":8192,"mtime":0,'
                         b'"needed_by":["App.app"],"path":"a","rdev":259,"size":0,"uid":0}\n')


if __name__ == "__main__":
    unittest.main()
