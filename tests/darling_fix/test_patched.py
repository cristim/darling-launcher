import fcntl
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest
import zlib
from unittest import mock

import fakes
from darling_fix import FixError, patched

REPO = "darlinghq/darling-x"
ENV = {"PATH": os.environ["PATH"], "HOME": "/nonexistent", "GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": "/dev/null",
       **{f"GIT_{who}_{what}": "x" for who in ("AUTHOR", "COMMITTER") for what in ("NAME", "EMAIL")}}


class Arms(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name).resolve()
        self.clone, self.source, self.out = self.root / "clone", self.root / "tree", self.root / "out"
        fakes.put(str(self.clone / "src/x.c"), "int a;\n")
        fakes.put(str(self.clone / "b"), "b\n")
        os.symlink("b", self.clone / "link")
        self.git("init", "-q")
        self.base = self.commit()
        shutil.copytree(self.clone, self.source / "src/external/x", symlinks=True, ignore=shutil.ignore_patterns(".git"))
        fakes.put(str(self.source / ".gitmodules"),
                  '[submodule "x"]\n\tpath = src/external/x\n\turl = ../darling-x.git\n')
        self.builds = []
        fake = mock.patch("darling_fix.build.build", self.build)
        fake.start()
        self.addCleanup(fake.stop)

    def git(self, *args):
        return subprocess.run(["git", *args], cwd=self.clone, env=ENV, check=True, capture_output=True).stdout.decode()

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "x")
        return self.git("rev-parse", "HEAD").strip()

    def build(self, nightly, source, build_dir, image, out, sandbox, overlays=None, changed=()):
        shown = {path: pathlib.Path(host).read_text() for path, host in (overlays or {}).items()}
        self.builds.append((os.path.basename(out), sandbox, shown, list(changed)))
        return {"out": out}

    def change(self, edit):
        """The patch and tree of an edit to the clone, which is put back afterwards."""
        edit()
        self.git("add", "-A")
        self.patch = self.root / "patch"
        self.patch.write_text(self.git("diff", "--cached", "--binary", "--no-renames"))
        self.tree = self.git("write-tree").strip()
        self.git("reset", "-q", "--hard")

    def arms(self, **changes):
        values = {"nightly": "n", "source": str(self.source), "build_dir": "b", "clone": str(self.clone), "repository": REPO,
                  "base": self.base, "patch": str(self.patch), "expected": self.tree, "image": "i", "out": str(self.out),
                  "sandbox": "confined", **changes}
        return patched.build_arms(**values)

    def edit(self):
        (self.clone / "src/x.c").write_text("int a, b;\n")

    def refused(self, message, **changes):
        with self.assertRaisesRegex(FixError, message):
            self.arms(**changes)
        self.assertEqual(self.builds, [])

    def test_the_component_tree_is_not_configured_meanwhile(self):
        self.change(self.edit)
        marker = self.root / ".component-tree-n"
        marker.touch()
        with open(marker, "rb+") as other:
            fcntl.flock(other, fcntl.LOCK_EX)
            self.refused("darling-component-tree is working on")
        shutil.rmtree(self.out)
        marker.unlink()
        marker.symlink_to("elsewhere")
        self.refused("cannot lock .*component-tree-n: ")
        shutil.rmtree(self.out)
        marker.unlink()
        marker.touch()
        build = self.build

        def locked(*args, **kwargs):
            with open(marker, "rb+") as other, self.assertRaises(BlockingIOError):
                fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return build(*args, **kwargs)
        with mock.patch("darling_fix.build.build", locked):
            self.arms()
        self.assertEqual(len(self.builds), 2)
        with open(marker, "rb+") as other:
            fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_builds_without_and_with_exactly_the_shown_patch(self):
        self.change(self.edit)
        head, index = self.git("rev-parse", "HEAD"), (self.clone / ".git/index").read_bytes()
        result = self.arms()
        name = "src/external/x/src/x.c"
        self.assertEqual(self.builds, [("control", "confined", {}, []), ("patched", "confined", {name: "int a, b;\n"}, [name])])
        self.assertEqual(result, {"tree": self.tree, "control": {"out": f"{self.out}/control"}, "patched": {"out": f"{self.out}/patched"}})
        self.assertEqual(self.out.stat().st_mode & 0o777, 0o700)
        self.assertEqual((self.source / name).read_text(), "int a;\n")
        self.assertEqual((self.git("rev-parse", "HEAD"), (self.clone / ".git/index").read_bytes()), (head, index))

    def test_the_superproject_itself(self):
        self.change(self.edit)
        source = self.root / "whole"
        shutil.copytree(self.clone, source, symlinks=True)
        self.arms(source=str(source), repository="darlinghq/darling")
        self.assertEqual(self.builds[1][3], ["src/x.c"])

    def test_another_tree_or_base_is_refused(self):
        self.change(self.edit)
        self.refused("not the one that was shown", expected=self.git("rev-parse", "HEAD^{tree}").strip())
        self.refused("not a full object id", base="HEAD", out=str(self.root / "o2"))
        self.refused("not a full object id", expected=self.tree[:12], out=str(self.root / "o3"))
        self.refused("git ls-tree failed", base="0" * 40, out=str(self.root / "o4"))

    def test_a_patch_without_an_effect_is_refused(self):
        self.change(self.edit)
        there = self.patch.read_text()
        back = there.replace("-int a;", "-X").replace("+int a, b;", "+int a;").replace("-X", "-int a, b;")
        self.patch.write_text(there + back.replace(there.split("\n")[1] + "\n", ""))
        self.refused("changes nothing", expected=self.git("rev-parse", "HEAD^{tree}").strip())

    def test_a_forged_object_in_the_clone_is_refused(self):
        self.change(self.edit)
        blob = self.git("rev-parse", f"{self.tree}:src/x.c").strip()
        path = self.clone / ".git/objects" / blob[:2] / blob[2:]
        path.chmod(0o644)
        path.write_bytes(zlib.compress(b"blob 10\0int EVIL;\n"))
        self.refused("damaged copy of src/x.c")

    def test_a_relative_output_directory(self):
        self.change(self.edit)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.root)
        self.arms(out="out")
        self.assertTrue((self.out / "patched-files").is_dir())

    def test_a_component_tree_that_is_not_the_base_is_refused(self):
        self.change(self.edit)
        tree = self.source / "src/external/x"
        for number, spoil in enumerate((lambda: (tree / "b").write_text("edited\n"), lambda: (tree / "b").unlink(),
                                        lambda: os.symlink("src/x.c", tree / "b"))):
            with self.subTest(number):
                spoil()
                self.refused("component tree", out=str(self.root / f"s{number}"))
        (tree / "b").unlink()
        (tree / "b").write_text("b\n")
        (tree / "link").unlink()
        os.symlink("src/x.c", tree / "link")
        self.refused("link in the component tree differs", out=str(self.root / "s9"))

    def test_only_the_content_of_existing_files_may_change(self):
        def linked():
            (self.clone / "b").unlink()
            os.symlink("src/x.c", self.clone / "b")

        def relinked():
            (self.clone / "link").unlink()
            os.symlink("src/x.c", self.clone / "link")
        for number, edit in enumerate((lambda: (self.clone / "new.c").write_text("x\n"), lambda: (self.clone / "b").unlink(),
                                       lambda: (self.clone / "b").rename(self.clone / "c"), linked, relinked,
                                       lambda: (self.clone / "b").chmod(0o755))):
            with self.subTest(number):
                self.change(edit)
                self.refused("only the content of existing files", out=str(self.root / f"e{number}"))

    def test_nothing_of_the_clone_or_tree_configures_git(self):
        self.change(self.edit)
        ran = self.root / "ran"
        fakes.put(str(self.root / "evil"), f"#!/bin/sh\necho x >> '{ran}'\ncat\n")
        os.chmod(self.root / "evil", 0o755)
        for key in ("core.fsmonitor", "filter.x.clean", "filter.x.smudge", "core.sshCommand"):
            self.git("config", key, str(self.root / "evil"))
        fakes.put(str(self.clone / ".git/info/attributes"), "* filter=x\n")
        self.arms()
        self.assertFalse(ran.exists())

    def test_the_repository_must_be_checked_out_once_and_out_must_be_new(self):
        self.change(self.edit)
        self.refused("checked out 0 times", repository="darlinghq/darling-y")
        self.out.mkdir()
        self.refused("cannot create")


if __name__ == "__main__":
    unittest.main()
