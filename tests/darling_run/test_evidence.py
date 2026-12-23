import hashlib
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import evidence  # noqa: E402

CRASH = """=== darling crash report v1 ===
process: pid 7 tid 7
signal: SIGABRT (6) si_code -6 (SI_TKILL)
fault: n/a
pc: /usr/lib/system/libsystem_kernel.dylib
lr: /usr/lib/system/libsystem_kernel.dylib
=== end darling crash report ===
"""
RAISE = """2026-12-21 22:47:43.374 Some App[7:3e8] Terminating app due to uncaught exception 'NSException', \
reason: '-[Conn setDelegate:]: unrecognized selector sent to instance 0x5610', stack: (
    1   CoreFoundation                      0x0000000300dfdf08 __exceptionPreprocess + 96,
    2   libobjc.A.dylib                     0x00000001800a691c objc_exception_throw + 88,
    3   Some Services                       0x0000000180bce170 ___GetConnection_block_invoke + 372,
    4   libdyld.dylib                       0x0000000304498960 start + 4
)
libc++abi: terminating due to uncaught exception of type NSException
"""
LOAD = """dyld: Library not loaded: /System/Library/PrivateFrameworks/X.framework/Versions/C/X
  Referenced from: /Applications/A.app/Contents/MacOS/A
  Reason: image not found
"""
UUID = "<4C4C4439-5555-3144-A103-9644079A6C2E>"


class EvidenceTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name).resolve()

    def log(self, text, expect=None):
        path = self.dir / "log"
        path.write_bytes(text.encode())
        return evidence.parse_log(path, expect)

    def test_crash_links_the_uncaught_exception(self):
        got = self.log("noise\x1b[31m\n" + RAISE + CRASH)
        self.assertEqual((got.crash.signal, got.crash.number, got.crash.fault), ("SIGABRT", 6, "n/a"))
        self.assertEqual(got.crash.reason, "NSException: -[Conn setDelegate:]: unrecognized selector sent "
                         "to instance 0x5610 [Some Services ___GetConnection_block_invoke + 372]")
        self.assertEqual(len(got.crash.frames), 4)
        self.assertEqual(len(got.raises), 1)
        self.assertIsNone(got.loaded)

    def test_caught_selector_is_a_raise_but_no_crash_reason(self):
        got = self.log("x -[A b]: unrecognized selector sent to instance 0x1\n" + CRASH)
        self.assertEqual([r.reason for r in got.raises], ["-[A b]: unrecognized selector sent to instance 0x1"])
        self.assertEqual(got.crash.reason, "")
        self.assertIsNone(self.log("all fine\n").crash)

    def test_crashes_are_told_apart_by_process_and_in_doubt_are_the_program_s(self):
        head, tail = CRASH.splitlines(True)[0], "".join(CRASH.splitlines(True)[2:])
        path = self.dir / "log"

        def crashes(text):
            path.write_text(text)
            got = evidence.parse_log(path, pid=7)
            return got.crash and got.crash.pid, got.child_crashes and got.child_crashes.count, got.crash is not None

        child = CRASH.replace("pid 7 ", "pid 8 ")
        self.assertEqual(crashes(child), (None, 1, False))
        # Two reports written at once: the program's process line is not right after a header of its own.
        self.assertEqual(crashes(head + head + "process: pid 7 tid 7\nprocess: pid 8 tid 8\n" + tail), (7, 1, True))
        # Cut off before it named a process, or the line is spoiled.
        self.assertEqual(crashes(child + head), (None, 1, True))
        self.assertEqual(crashes(head + tail), (None, None, True))

    def test_expect_reads_the_cleaned_log(self):
        got = self.log("RESULT FAIL\x07\n", {"regex": r"RESULT (\w+)$", "want": "FAIL"}).verdict
        self.assertEqual((got["verdict"], got["expectation_met"], got["context"]), ("FAIL", True, ["RESULT FAIL"]))

    def test_a_separate_stderr_is_read_for_everything_but_the_verdict(self):
        errors = self.dir / "stderr"
        errors.write_text(RAISE + CRASH + LOAD + f"dyld: loaded: {UUID} /usr/lib/e.dylib\nRESULT FAIL\n")
        out = self.dir / "log"
        out.write_text("RESULT PASS\n")
        got = evidence.parse_log(out, {"regex": r"RESULT (\w+)", "want": "PASS"}, errors)
        self.assertEqual((got.verdict["verdict"], got.loaded, got.crash.signal, len(got.raises), len(got.load_failures)),
                         ("PASS", ("/usr/lib/e.dylib",), "SIGABRT", 1, 1))
        out.write_text("x\n")
        errors.write_text("y\n" * (evidence.MAX_LOG // 2 + 1))
        self.assertTrue(evidence.parse_log(out, None, errors).truncated)
        errors.unlink()
        os.symlink(out, errors)
        with self.assertRaises(OSError):
            evidence.parse_log(out, None, errors)

    def test_cache_source_needs_a_clean_policy_line_a_loaded_image_and_no_load_error(self):
        lib = "/System/Library/Frameworks/V.framework/Versions/A/V"
        want = [{"name": lib, "source": "cache"}]
        line = f"cache load source {lib}: policy=cache allow_list=hit\n"
        loaded = f"dyld: loaded: {lib}\n"

        def status(text):
            path = self.dir / "log"
            path.write_text(text)
            return evidence.classify(evidence.parse_log(path, cached=[lib]), want)

        self.assertEqual(status(line + loaded), (None, None))
        other = "cache load source /usr/lib/V: policy=disk allow_list=miss\ndyld: cache image /usr/lib/V: old -> disk\n"
        self.assertEqual(status(line + loaded + other), (None, None))
        errors = (
            f"PROV dlopen failed: dlopen({lib}, 2): Symbol not found: _u\n  Referenced from: /x/usr/lib/a\n",
            f"x dlopen({lib}, 2): no suitable image found.  Did find:\n",
            "dlsym(0x1, _f): symbol not found\n",
            "dlopen(/usr/lib/libz.dylib, 2): Symbol not found: _u\n",
            "/opt/probe: Symbol not found: _u\n",
            "optional Library not loaded: /opt/unrelated\n",
            "  Reason: image not found\n")
        for why, text in [("load error", line + loaded + error) for error in errors] + [
                ("no policy=cache line", loaded),
                ("DYLD_PRINT_CACHE_POLICY", loaded),
                ("no policy=cache line", loaded + "echoed " + line),
                ("no policy=cache line", loaded + line.replace(lib, "/other" + lib)),
                ("policy=disk", line + loaded + line.replace("=cache", "=disk")),
                ("policy=disk", loaded + "cut" + line.replace("=cache", "=disk")),
                ("policy=disk", loaded + line.rstrip() + " " + line.replace("=cache", "=disk")),
                ("went to disk", line + loaded + f"dyld: cache image {lib}: from-darling entry '{lib}' -> disk\n"),
                ("output was cut", line + loaded + "y" * 5000 + " Symbol not found: _u\n"),
                ("another image", line + loaded + "dyld: loaded: /opt/V\n"),
                ("list of loaded images", line + loaded + "".join(f"dyld: loaded: /i/{n}\n" for n in range(evidence.MAX_LOADED))),
                ("not loaded", line + "dyld: loaded: /usr/lib/other\n"),
                ("no loaded images", line)]:
            got = status(text)
            self.assertEqual(got[0], "unverified", text[:300])
            self.assertIn(why, got[1], text[:300])
        self.assertFalse(evidence.parse_log(self.dir / "log").clipped)
        (self.dir / "log").write_text("y" * 5000 + "\n")
        self.assertTrue(evidence.parse_log(self.dir / "log").clipped)
        path = self.dir / "log"
        path.write_text(line + loaded + "y\n" * (evidence.MAX_LOG // 2 + 1))
        self.assertEqual(evidence.parse_log(path, cached=[lib]).cache, {lib: "the output was cut"})

    def test_load_failure_status(self):
        expect = {"regex": "RESULT (PASS|FAIL)", "want": "FAIL"}
        got = self.log(LOAD)
        self.assertEqual(got.load_failures[0].count(";"), 2)
        self.assertEqual(evidence.classify(got)[0], "load_failed")
        self.assertEqual(evidence.classify(self.log(LOAD, expect))[0], "INVALID")
        self.assertEqual(evidence.classify(self.log("RESULT FAIL\n" + LOAD, expect))[0], "load_failed")
        symbol = self.log("dyld[9]: Symbol not found: _f\n  Expected in: /usr/lib/a\n")
        self.assertEqual(symbol.load_failures, ("Symbol not found: _f; Expected in: /usr/lib/a",))

    def test_expect_loaded_never_passes_without_proof(self):
        lib = self.dir / "lib.dylib"
        lib.write_bytes(b"x")
        want = [{"name": "lib", "path": str(lib)}]
        ok = self.log(f"dyld: loaded: {UUID} /Volumes/SystemRoot{lib}\n")
        self.assertEqual(evidence.classify(ok, want), (None, None))
        for text in ("quiet\n", f"dyld: loaded: {UUID} /usr/lib/other.dylib\n"):
            self.assertEqual(evidence.classify(self.log(text), want)[0], "unverified", text)

    def test_a_second_image_with_the_same_install_name_is_a_load_failure(self):
        framework = self.dir / "K.framework/Versions/A"
        framework.mkdir(parents=True)
        (framework / "K").write_bytes(b"x")
        want = [{"name": "K", "path": str(framework / "K")}]
        ours = f"dyld: loaded: {UUID} /Volumes/SystemRoot{framework}/K\n"
        self.assertEqual(evidence.classify(self.log(ours), want), (None, None))
        for other in ("/System/Library/Frameworks/K.framework/Versions/C/K", "/Volumes/SystemRoot/else/K.framework/K"):
            for text in (ours + f"dyld: loaded: {UUID} {other}\n", f"dyld[3]: {UUID} {other}\n"):
                status, reason = evidence.classify(self.log(text), want)
                self.assertEqual(status, "load_failed", text)
                self.assertIn(other, reason)
        new = self.dir / "libfoo-new.dylib"
        new.write_bytes(b"x")
        want = [{"name": "libfoo.dylib", "path": str(new)}]
        ours = f"dyld: loaded: {UUID} /Volumes/SystemRoot{new}\n"
        self.assertEqual(evidence.classify(self.log(ours), want), (None, None))
        old = ours + f"dyld: loaded: {UUID} /usr/lib/libfoo.dylib\n"
        self.assertEqual(evidence.classify(self.log(old), want)[0], "load_failed")
        cached = ours + "dyld: loaded: /usr/lib/libfoo.dylib\n"
        self.assertEqual(evidence.classify(self.log(cached), want)[0], "load_failed")
        many = "".join(f"dyld: loaded: /usr/lib/lib{n}.dylib\n" for n in range(1000)) * 5
        self.assertEqual(evidence.classify(self.log(many + cached), want)[0], "load_failed")
        self.assertEqual(evidence.classify(self.log(many + ours), want), (None, None))
        self.assertIsNone(self.log("dyld: /usr/lib/libfoo.dylib\n").loaded)

    def test_caught_selectors_are_deduplicated_and_never_hide_the_uncaught_one(self):
        loop = "".join(f"-[A b]: unrecognized selector sent to instance 0x{i:x}\n" for i in range(200))
        many = "".join(f"-[C{i} d]: unrecognized selector sent to instance 0x1\n" for i in range(200))
        got = self.log(loop + many + RAISE + CRASH)
        self.assertEqual(len(got.raises), evidence.MAX_ITEMS)
        self.assertEqual(sum(r.reason.startswith("-[A b]") for r in got.raises), 1)
        self.assertIn("setDelegate", got.raises[-1].reason)
        self.assertIn("setDelegate", got.crash.reason)

    def test_collect_counts_are_distinct(self):
        rows = [("a", "_s", "/p", "strong"), ("b", "_s", "/p", "strong"), ("a", "_s", "/q", "strong"),
                ("a", "_w", "/p", "weak"), ("b", "_w", "/p", "weak"), ("b", "_s", "/p", "weak")]
        path = self.dir / "c.missing"
        path.write_text("# process pid=1\nshort\n" + "".join(
            f"{i}\t{s}\t{p}\t1\t{k}\tnonlazy\ttrap\t-\t1\n" for i, s, p, k in rows))
        got = evidence.parse_collect(path)
        self.assertEqual((got.strong, got.weak, got.truncated), (2, 1, False))
        self.assertTrue(evidence.parse_collect(path, limit=60).truncated)
        self.assertIsNone(evidence.parse_collect(self.dir / "none"))

    def test_guest_files_are_bounded_and_must_be_regular(self):
        path = self.dir / "big"
        path.write_bytes(b"head\n" + b"y" * 10000 + b"\ntail\n")
        lines, truncated = evidence.read_lines(path, limit=100)
        self.assertEqual((lines[0], lines[-2], truncated), ("head", "tail", True))
        os.symlink(path, self.dir / "link")
        os.mkfifo(self.dir / "fifo")
        for bad in ("link", "fifo"):
            with self.assertRaises(OSError):
                evidence.read_lines(self.dir / bad)
        self.assertEqual(evidence.sha256_file(self.dir / "link"), hashlib.sha256(path.read_bytes()).hexdigest())
        for bad in ("fifo", "."):
            with self.assertRaises(OSError) as raised:
                evidence.sha256_file(self.dir / bad)
            self.assertEqual((raised.exception.filename, raised.exception.strerror), (str(self.dir / bad), "not a regular file"))


if __name__ == "__main__":
    unittest.main()
