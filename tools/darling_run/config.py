# SPDX-License-Identifier: GPL-3.0-or-later
"""The user's run configuration: <XDG_CONFIG_HOME or ~/.config>/cristim/darling-launcher-run.json."""
from dataclasses import dataclass
import json
import os
import re
import stat

CONFIG_NAME = "cristim/darling-launcher-run.json"
MAX_CONFIG_BYTES = 64 * 1024
ROOT_KEYS = ("slot_roots", "install_roots", "app_roots", "override_roots")
KEYS = ("gate", "extra_env_names", "disk_floor_mb", "btrfs_metadata_max_pct", "limits") + ROOT_KEYS
PLACEHOLDERS = ("{slot}", "{wait}")
ENV_NAME_RE = re.compile(r"[A-Z_][A-Z0-9_]{0,127}")


class ConfigError(Exception):
    pass


@dataclass(frozen=True)
class RunConfig:
    data_dir: str
    gate_argv: tuple  # None: no gate configured, nothing may start
    gate_status_argv: tuple
    slot_roots: tuple
    install_roots: tuple
    app_roots: tuple
    override_roots: tuple
    extra_env_names: tuple
    disk_floor_mb: int  # None: no floor
    btrfs_metadata_max_pct: int
    max_run_s: int  # ceiling on the bounds of one request, all arms together

    @property
    def mount_root(self):
        return self.data_dir + "/mounts"


def _absolute(label, value):
    if not isinstance(value, str) or "\0" in value or not value.startswith("/") or os.path.normpath(value) != value:
        raise ConfigError(f"{label} must be a normalized absolute path, got {value!r}")
    return value


def config_path(environ):
    base = environ.get("XDG_CONFIG_HOME")
    base = _absolute("XDG_CONFIG_HOME", base) if base else _absolute("HOME", environ.get("HOME", "")) + "/.config"
    return f"{base}/{CONFIG_NAME}"


def _check_private(info, what):
    if info.st_uid != os.getuid():
        raise ConfigError(f"{what} is not owned by you")
    if info.st_mode & 0o022:
        raise ConfigError(f"{what} is group or world writable")


def _read(path):
    """The parsed file, or None when it does not exist."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except FileNotFoundError:
        return None
    except OSError as error:
        raise ConfigError(f"cannot open {path}: {error.strerror}")
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise ConfigError(f"{path} is not a regular file")
        _check_private(info, path)
        _check_private(os.stat(os.path.dirname(path)), os.path.dirname(path))
        raw = os.read(fd, MAX_CONFIG_BYTES + 1)
    finally:
        os.close(fd)
    if len(raw) > MAX_CONFIG_BYTES:
        raise ConfigError(f"{path} is larger than {MAX_CONFIG_BYTES} bytes")
    try:
        return json.loads(raw.decode("utf-8"))
    except (ValueError, RecursionError) as error:
        raise ConfigError(f"{path} is not valid JSON: {error}")


def _strings(label, value):
    if not isinstance(value, list) or not all(isinstance(v, str) and v and "\0" not in v for v in value):
        raise ConfigError(f"{label} must be a list of non-empty strings")
    return tuple(value)


def _argv(label, value):
    argv = _strings(label, value)
    if not argv or not argv[0].startswith("/"):
        raise ConfigError(f"{label} must start with an absolute program path")
    for element in argv:
        if element not in PLACEHOLDERS and (any(p in element for p in PLACEHOLDERS) or re.fullmatch(r"\{\w*\}", element)):
            raise ConfigError(f"{label}: placeholders are {' and '.join(PLACEHOLDERS)}, each a whole element, got {element!r}")
    return argv


def _number(data, key, low, high):
    value = data.get(key)
    if value is not None and (type(value) is not int or not low <= value <= high):
        raise ConfigError(f"{key} must be an integer from {low} to {high}")
    return value


def load(environ):
    home = _absolute("HOME", environ.get("HOME", ""))
    override = environ.get("DARLING_LAUNCHER_DATA_DIR")
    data_dir = _absolute("DARLING_LAUNCHER_DATA_DIR", override) if override else home + "/.darling-launcher"
    data = _read(config_path(environ))
    if data is None:
        data = {}
    if not isinstance(data, dict) or set(data) - set(KEYS):
        raise ConfigError(f"the run configuration must be an object with keys from: {', '.join(KEYS)}")
    gate = data.get("gate")
    if gate is not None and (not isinstance(gate, dict) or "argv" not in gate or set(gate) - {"argv", "status_argv"}):
        raise ConfigError("gate must be an object with argv and optionally status_argv")
    gate_argv = _argv("gate.argv", gate["argv"]) if gate is not None else None
    if gate_argv is not None and "{slot}" not in gate_argv:
        raise ConfigError("gate.argv must pass {slot} to the gate")
    status_argv = _argv("gate.status_argv", gate["status_argv"]) if gate and "status_argv" in gate else None
    defaults = {"slot_roots": [data_dir + "/prefixes"], "install_roots": [data_dir + "/runtimes"]}
    roots = {}
    for key in ROOT_KEYS:
        roots[key] = tuple(_absolute(key, v) for v in _strings(key, data.get(key, defaults.get(key, []))))
        if "/" in roots[key]:
            raise ConfigError(f"{key} must not contain /")
    extra = _strings("extra_env_names", data.get("extra_env_names", []))
    if not all(ENV_NAME_RE.fullmatch(name) for name in extra):
        raise ConfigError("extra_env_names must be upper-case environment variable names")
    limits = data.get("limits", {})
    if not isinstance(limits, dict) or set(limits) - {"max_run_s"}:
        raise ConfigError("limits must be an object with optionally max_run_s")
    max_run_s = _number(limits, "max_run_s", 10, 86400)
    return RunConfig(max_run_s=5400 if max_run_s is None else max_run_s, data_dir=data_dir, gate_argv=gate_argv, gate_status_argv=status_argv, extra_env_names=extra,
                     disk_floor_mb=_number(data, "disk_floor_mb", 0, 10**9),
                     btrfs_metadata_max_pct=_number(data, "btrfs_metadata_max_pct", 1, 100), **roots)
