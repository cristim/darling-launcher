# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from darling_run import config  # noqa: E402

GATE = {"argv": ["/bin/gate", "-p", "{slot}", "-w", "{wait}", "--"]}


class ConfigTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.home = os.path.realpath(temporary.name)
        self.environ = {"HOME": self.home}
        self.path = Path(self.home, ".config/cristim/darling-launcher-run.json")
        self.path.parent.mkdir(parents=True)
        self.path.parent.chmod(0o700)

    def write(self, value, mode=0o600):
        self.path.write_text(value if isinstance(value, str) else json.dumps(value))
        self.path.chmod(mode)

    def refused(self, pattern):
        with self.assertRaisesRegex(config.ConfigError, pattern):
            config.load(self.environ)

    def test_missing_file_means_no_gate_and_minimal_roots(self):
        loaded = config.load(self.environ)
        self.assertIsNone(loaded.gate_argv)
        data = self.home + "/.darling-launcher"
        self.assertEqual((loaded.slot_roots, loaded.install_roots), ((data + "/prefixes",), (data + "/runtimes",)))
        self.assertEqual((loaded.app_roots, loaded.override_roots, loaded.disk_floor_mb), ((), (), None))
        self.assertEqual(loaded.max_run_s, 5400)

    def test_full_file_and_xdg(self):
        self.write({"gate": {**GATE, "status_argv": ["/bin/status"]}, "app_roots": ["/srv/a"], "extra_env_names": ["MY_VAR"],
                    "disk_floor_mb": 6000, "btrfs_metadata_max_pct": 88, "limits": {"max_run_s": 60}})
        loaded = config.load({"HOME": "/nonexistent", "XDG_CONFIG_HOME": self.home + "/.config"})
        self.assertEqual((loaded.gate_argv[2], loaded.gate_status_argv), ("{slot}", ("/bin/status",)))
        self.assertEqual(loaded.max_run_s, 60)
        self.assertEqual((loaded.app_roots, loaded.extra_env_names, loaded.disk_floor_mb, loaded.btrfs_metadata_max_pct),
                         (("/srv/a",), ("MY_VAR",), 6000, 88))

    def test_other_variables_do_not_move_the_file(self):
        self.write({"gate": GATE})
        environ = {**self.environ, "DARLING_LAUNCHER_RUN_CONFIG": "/x", "DARLING_LAUNCHER_CONFIG": "/x"}
        self.assertIsNotNone(config.load(environ).gate_argv)

    def test_malformed(self):
        cases = (("{", "not valid JSON"), ("[" * 30000, "not valid JSON"), ("x" * 70000, "larger than"),
                 ([], "must be an object"), ({"nope": 1}, "must be an object"),
                 ({"gate": []}, "gate must"), ({"gate": {}}, "gate must"), ({"gate": {**GATE, "x": 1}}, "gate must"),
                 ({"gate": {"argv": []}}, "absolute program"), ({"gate": {"argv": ["gate", "{slot}"]}}, "absolute program"),
                 ({"gate": {"argv": "/bin/gate"}}, "list of non-empty"),
                 ({"gate": {"argv": ["/g", "--p={slot}"]}}, "whole element"),
                 ({"gate": {"argv": ["/g", "{slot}", "{other}"]}}, "whole element"),
                 ({"gate": {"argv": ["/g", "{wait}"]}}, r"pass \{slot\}"),
                 ({"gate": {**GATE, "status_argv": ["s"]}}, "status_argv"),
                 ({"slot_roots": "/a"}, "list of"), ({"app_roots": ["a"]}, "absolute path"),
                 ({"app_roots": ["/a/../b"]}, "absolute path"), ({"override_roots": ["/"]}, "must not contain /"),
                 ({"extra_env_names": ["a b"]}, "upper-case"), ({"disk_floor_mb": -1}, "integer"),
                 ({"disk_floor_mb": True}, "integer"), ({"limits": {"x": 1}}, "limits"),
                 ({"limits": []}, "limits"), ({"limits": {"max_run_s": 0}}, "integer"), ({"btrfs_metadata_max_pct": 101}, "integer"))
        for value, pattern in cases:
            with self.subTest(value=str(value)[:60]):
                self.write(value)
                self.refused(pattern)

    def test_permissions_and_ownership(self):
        for mode in (0o620, 0o602):
            self.write({}, mode)
            self.refused("writable")
        self.write({})
        self.path.parent.chmod(0o722)
        self.refused("writable")
        self.path.parent.chmod(0o700)
        with patch.object(config.os, "getuid", return_value=os.getuid() + 1):
            self.refused("not owned")

    def test_symlink_and_non_regular_file(self):
        target = Path(self.home, "real.json")
        target.write_text("{}")
        self.path.symlink_to(target)
        self.refused("cannot open")
        self.path.unlink()
        self.path.mkdir()
        self.refused("not a regular file")

    def test_bad_environment(self):
        for environ in ({}, {"HOME": "rel"}, {"HOME": self.home, "XDG_CONFIG_HOME": "rel"},
                        {"HOME": self.home, "DARLING_LAUNCHER_DATA_DIR": "rel"}):
            with self.subTest(environ=environ), self.assertRaises(config.ConfigError):
                config.load(environ)


if __name__ == "__main__":
    unittest.main()
