import contextlib
import hashlib
import os
import shutil
import signal
import socket
import sys
import tempfile
import time
import unittest

import fakes
from darling_fix import FixError, run, sandbox


class Run(unittest.TestCase):
    def call(self, code, **kwargs):
        with tempfile.TemporaryDirectory() as scratch:
            return run.run([sys.executable, "-c", code], scratch, scratch, **kwargs)

    def test_fixed_environment_and_sandbox_prefix(self):
        code = "import os,sys;print(sorted(os.environ));sys.stdout.write(os.environ.get('IN','no'))"
        self.assertNotIn("USER", self.call(code))
        self.assertTrue(self.call(code, sandbox=["/usr/bin/env", "IN=box"]).endswith("box"))

    def test_limits(self):
        for code, kwargs, message in (("import time;time.sleep(30)", {"timeout": 0.5}, "time limit"),
                                      ("print('x'*100000)", {"limit": 1000}, "output limit"),
                                      ("raise SystemExit('boom')", {}, "status 1:\nboom")):
            started = time.monotonic()
            with self.subTest(message=message), self.assertRaisesRegex(FixError, message):
                self.call(code, **kwargs)
            self.assertLess(time.monotonic() - started, 10)

    def test_nothing_a_command_started_outlives_it(self):
        with tempfile.TemporaryDirectory() as scratch:
            marker = scratch + "/late"
            child = "import sys,time;time.sleep(1);open(sys.argv[1],'w')"
            code = f"import subprocess,sys;subprocess.Popen([sys.executable,'-c',{child!r},sys.argv[1]],stdout=-3,stderr=-3)"
            run.run([sys.executable, "-c", code, marker], scratch, scratch)
            time.sleep(1.5)
            self.assertFalse(os.path.exists(marker))


class Judge(unittest.TestCase):
    HOST = {"pid": "pid:[1]", "net": "net:[1]", "mounts": {"/usr/lib/fw"}}

    def report(self, **changes):
        mounts = [["/", False, "tmpfs", False], ["/usr", False, "btrfs", False], ["/proc", True, "proc", False],
                  ["/dev", False, "tmpfs", False], ["/dev/null", True, "devtmpfs", True],
                  ["/dev/pts", True, "devpts", False], ["/in", False, "btrfs", False], ["/out/work", True, "btrfs", False],
                  ["/usr/lib/fw", False, "btrfs", False]]
        good = {"pid": "pid:[2]", "net": "net:[2]", "mounts": mounts, "stray": [], "writable": [], "work": True,
                "sockets": []}
        for key, value in changes.items():
            good[key] = mounts + [value] if key == "mounts" else value
        return good

    def test_only_the_bound_paths_exist_and_only_work_is_writable(self):
        sandbox.judge(self.report(), ["/in"], "/out/work", self.HOST)
        for change, message in (
                ({"pid": "pid:[1]"}, "no PID namespace"), ({"net": "net:[1]"}, "no network namespace"),
                ({"work": False}, "cannot write"), ({"writable": ["/in"]}, "it can write /in"),
                ({"stray": ["/root/.ssh"]}, "more than the bound paths"),
                ({"sockets": ["/run/docker.sock"]}, "host sockets"),
                ({"mounts": ["/run/media", False, "btrfs", False]}, "mounted at /run/media"),
                ({"mounts": ["/usr/local/h", False, "btrfs", False]}, "mounted at /usr/local/h"),
                ({"mounts": ["/usr/lib/fw", True, "tmpfs", False]}, "mounted"),
                ({"mounts": ["/dev/h", False, "btrfs", False]}, "mounted at /dev/h"),
                ({"mounts": ["/proc/h", False, "btrfs", False]}, "mounted at /proc/h"),
                ({"mounts": ["/in/sub", True, "btrfs", False]}, "mounted at /in/sub"),
                ({"mounts": ["/in", True, "btrfs", False]}, "/in is mounted writable"),
                ({"mounts": ["/dev/shm", True, "tmpfs", False]}, "mounted")):
            with self.subTest(message=message), self.assertRaisesRegex(FixError, message):
                sandbox.judge(self.report(**change), ["/in"], "/out/work", self.HOST)

    def test_only_an_overlaid_file_may_be_mounted_inside_an_input_and_it_has_to_show_the_overlay(self):
        with tempfile.TemporaryDirectory() as root:
            file = fakes.put(os.path.realpath(root) + "/patched", "new")
            shown = hashlib.sha256(b"new").hexdigest()
            mount, overlays = ["/in/x.c", False, "btrfs", False], {"/in/x.c": file}
            good = dict(self.report(mounts=mount), overlays={"/in/x.c": shown})
            sandbox.judge(good, ["/in"], "/out/work", self.HOST, overlays)
            for report, message in (
                    (dict(self.report(), overlays={"/in/x.c": shown}), "does not show its overlay"),
                    (dict(good, overlays={"/in/x.c": "old"}), "does not show its overlay"),
                    (dict(self.report(mounts=["/in/x.c", True, "btrfs", False]), overlays=good["overlays"]),
                     "mounted writable"),
                    (dict(good, mounts=good["mounts"] + [["/in/y.c", False, "btrfs", False]]),
                     "mounted at /in/y.c")):
                with self.subTest(message=message), self.assertRaisesRegex(FixError, message):
                    sandbox.judge(report, ["/in"], "/out/work", self.HOST, overlays)
            with self.assertRaisesRegex(FixError, "mounted at /in/x.c"):
                sandbox.judge(good, ["/in"], "/out/work", self.HOST)

    def test_an_overlay_is_a_regular_file_over_an_existing_file_of_an_input(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = os.path.realpath(temporary)
            tree, work = root + "/src", root + "/out/work"
            target, host = fakes.put(tree + "/x.c"), fakes.put(root + "/patched/x.c")
            outside, unpatched = fakes.put(root + "/outside"), fakes.put(work + "/x.c")
            os.symlink(host, root + "/link")
            os.symlink("x.c", tree + "/link.c")
            os.symlink(root, tree + "/up")
            argv = sandbox.bubblewrap([tree], work, {target: host})
            at = argv.index(target)
            self.assertEqual(argv[at - 2:at], ["--ro-bind", host])
            self.assertGreater(at, argv.index(tree))
            for overlays, message in (({target: root + "/link"}, "refused the overlay"),
                                      ({target: tree}, "refused the overlay"),
                                      ({target: root + "/none"}, "refused the overlay"),
                                      ({target: unpatched}, "refused the overlay"),
                                      ({outside: host}, "in the source tree"),
                                      ({tree + "/new.c": host}, "in the source tree"),
                                      ({tree + "/link.c": host}, "in the source tree"),
                                      ({tree + "/up/outside": host}, "in the source tree"),
                                      ({tree + "/../outside": host}, "in the source tree"),
                                      ({tree: host}, "in the source tree")):
                with self.subTest(overlays=overlays), self.assertRaisesRegex(FixError, message):
                    sandbox.bubblewrap([tree], work, overlays)


@unittest.skipUnless(shutil.which("bwrap"), "bwrap is not installed")
class Probe(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = os.path.realpath(temporary.name)
        self.inputs = [root + "/src", root + "/build", root + "/out"]
        self.build, self.work = self.inputs[1], root + "/out/work"
        for path in (*self.inputs, self.build + "/sub", self.work + "/tmp", root + "/media"):
            os.makedirs(path)
        self.media = root + "/media"
        self.good = sandbox.bubblewrap(self.inputs, self.work)

    def plus(self, *extra):
        end = self.good.index("--remount-ro")
        return [*self.good[:end], *extra, *self.good[end:]]

    def check(self, prefix):
        sandbox.check(prefix, self.work, self.inputs, self.work + "/tmp")

    def refused(self, prefix, message):
        with self.assertRaisesRegex(FixError, message):
            self.check(prefix)

    def end_leftovers(self):
        """Ends the sandboxes that show this test's own temporary directory; returns how many there were."""
        found = 0
        for pid in filter(str.isdigit, os.listdir("/proc")):
            with contextlib.suppress(OSError):  # it ended meanwhile, or belongs to someone else
                with open(f"/proc/{pid}/cmdline", "rb") as stream:
                    argv = stream.read().split(b"\0")
                if argv[0] == b"bwrap" and self.work.encode() in argv:
                    os.kill(int(pid), signal.SIGKILL)
                    found += 1
        return found

    def test_the_standard_prefix_passes(self):
        self.check(self.good)

    def test_the_host_root_is_refused(self):
        self.refused(["bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "--bind", self.work,
                      self.work, "--unshare-pid", "--unshare-net", "--die-with-parent"], "mounted writable|mounted at")

    def test_a_writable_subdirectory_of_an_input_is_refused(self):
        self.refused(self.plus("--bind", self.build + "/sub", self.build + "/sub"), "mounted at .*/sub")

    def test_a_child_that_outlives_the_step_is_refused(self):
        self.addCleanup(self.end_leftovers)  # the point of this prefix is that its processes stay
        self.refused([a for a in self.good if a != "--die-with-parent"], "outlives")
        self.assertTrue(self.end_leftovers())

    def test_anything_else_that_is_visible_is_refused(self):
        self.refused(self.plus("--ro-bind", self.media, "/run/media"), "mounted at /run/media")

    def test_a_host_socket_inside_an_input_is_refused(self):
        with socket.socket(socket.AF_UNIX) as listener:
            name = os.path.relpath(self.build + "/s")
            listener.bind(self.build + "/s" if len(self.build) < 100 else name)
            listener.listen()
            self.refused(self.good, "host sockets")


if __name__ == "__main__":
    unittest.main()
