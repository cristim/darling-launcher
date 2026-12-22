import os
import shutil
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

    def test_the_standard_prefix_passes(self):
        self.check(self.good)

    def test_the_host_root_is_refused(self):
        self.refused(["bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "--bind", self.work,
                      self.work, "--unshare-pid", "--unshare-net", "--die-with-parent"], "mounted writable|mounted at")

    def test_a_writable_subdirectory_of_an_input_is_refused(self):
        self.refused(self.plus("--bind", self.build + "/sub", self.build + "/sub"), "mounted at .*/sub")

    def test_a_child_that_outlives_the_step_is_refused(self):
        self.refused([a for a in self.good if a != "--die-with-parent"], "outlives")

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
