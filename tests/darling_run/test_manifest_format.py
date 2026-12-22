# SPDX-License-Identifier: GPL-3.0-or-later
"""The manifest reader against a file the C++ code wrote."""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools"))
from darling_run import manifest  # noqa: E402

# Manifest::save of a scan of the tree test_manifest.py builds, with the uid, times and inodes of that run.
CPP_MANIFEST = HERE.parent / "fixtures/written-by-cpp.manifest"
CPP_DIGEST = "49fa6cef31a0244d8c0288d61e8abcde429426b197a3f49f7d971d343d68c437"  # the receipt C++ wrote beside it


class FormatTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.folder = temporary.name

    def test_the_shipped_digest_is_the_one_cpp_recorded(self):
        entries = manifest.load(str(CPP_MANIFEST))
        self.assertEqual(len(entries), 15)
        self.assertIn(b'usr/lib/n\xff\n%"\\ +x', entries)
        self.assertEqual(entries[b"usr/link"].target, b"../\xfe target")
        self.assertEqual(entries[b"top"].overlay, {b"redirect": b"/o\xffld"})
        self.assertEqual(hashlib.sha256(b"".join(map(manifest.shipped, entries.values()))).hexdigest(), CPP_DIGEST)

    def test_each_rule_of_the_format_is_enforced(self):
        header = {"format": manifest.FORMAT, "version": manifest.VERSION}
        entry = {"path": "a", "mode": 0o100644, "uid": 0, "size": 0, "mtime": 0, "ctime": 0, "inode": 0}
        link = {**entry, "mode": 0o120777, "target": "b"}
        line = lambda content: (json.dumps(content, separators=(",", ":")) + "\n").encode()

        def load(entries=(entry,), head=header, count=None, **trailer):
            body = line(head) + b"".join(map(line, entries))
            path = Path(self.folder, "m")
            path.write_bytes(body + line({"entries": len(entries) if count is None else count,
                                          "sha256": hashlib.sha256(body).hexdigest(), **trailer}))
            return manifest.load(str(path))

        without = lambda key, whole=entry: {name: value for name, value in whole.items() if name != key}
        refused = {
            "Not a manifest": [{"head": {**header, "format": "x"}}, {"head": {"version": 1}}],
            "Unknown manifest version": [{"head": {**header, "version": 2}}, {"head": {**header, "version": "1"}}],
            "header has an unknown field": [{"head": {**header, "extra": 1}}],
            "trailer has an unknown field": [{"extra": 1}],
            "Manifest is damaged": [{"count": 2}, {"count": True}, {"sha256": "0" * 64}],
            "unknown field acl": [{"entries": [{**entry, "acl": 1}]}],
            **{f"bad {key}": [{"entries": [without(key)]}, *({"entries": [{**entry, key: value}]} for value in (True, "1", 1 << 63))]
               for key in ("uid", "size", "mtime", "ctime", "inode")},
            "bad mode": [{"entries": [without("mode")]}, {"entries": [{**entry, "mode": "1"}]}],
            "bad path": [{"entries": [without("path")]}, {"entries": [{**entry, "path": 1}]},
                         {"entries": [{**entry, "path": "a%00"}]}, {"entries": [{**entry, "path": "/a"}]}],
            "bad rdev": [{"entries": [{**entry, "rdev": value}]} for value in (0, -1, "1")],
            "bad sha256": [{"entries": [{**entry, "sha256": value}]} for value in ("0" * 63, "0" * 65, 1)],
            "bad target": [{"entries": [value]} for value in
                           (without("target", link), {**entry, "target": "b"}, {**link, "target": "%62"}, {**link, "target": 1})],
            "bad class": [{"entries": [{**entry, "class": value}]} for value in ("x", "")],
            "bad overlay": [{"entries": [{**entry, "overlay": value}]} for value in ([], "x", {"%61": "b"}, {"a": "%62"}, {"a": 1})],
        }
        for expected, cases in refused.items():
            for case in cases:
                with self.subTest(expected, case=case), self.assertRaisesRegex(manifest.Damaged, expected):
                    load(**case)
        accepted = [entry, link, {**entry, "rdev": 1, "sha256": "0" * 64, "overlay": {"a": "b"}, "needed_by": []}]
        accepted += [{**entry, "class": name} for name in manifest.CLASSES]
        for content in accepted:
            with self.subTest(content=content):
                self.assertEqual(list(load([content])), [b"a"])

    def test_a_line_over_the_limit_is_refused(self):
        entries = CPP_MANIFEST.read_bytes().splitlines(keepends=True)
        longest = max(map(len, entries))
        with patch.object(manifest, "MAX_LINE", longest):
            self.assertEqual(len(manifest.load(str(CPP_MANIFEST))), 15)
        with patch.object(manifest, "MAX_LINE", longest - 2), self.assertRaisesRegex(manifest.Damaged, "truncated or damaged"):
            manifest.load(str(CPP_MANIFEST))

    def test_the_shipped_form_of_the_fields_no_installer_writes(self):
        entry = manifest.Entry(b"a", 0o20000, rdev=259, extra={"class": "library", "needed_by": ["App.app"]})
        self.assertEqual(manifest.shipped(entry), b'{"class":"library","ctime":0,"inode":0,"mode":8192,"mtime":0,'
                         b'"needed_by":["App.app"],"path":"a","rdev":259,"size":0,"uid":0}\n')


if __name__ == "__main__":
    unittest.main()
