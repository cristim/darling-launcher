# SPDX-License-Identifier: GPL-3.0-or-later
"""Validates a run request and normalizes it: host paths resolved, defaults filled, top-level env and per-app
expect and expect_loaded folded into each arm. An app's own env and prepend stay on the app (outcome.effective)."""
import json
import os
import re
import stat

from . import evidence, fields, nightly, paths, verdict
from .fields import RequestError

MAX_REQUEST_BYTES = 256 * 1024
MAX_APPS, MAX_ARMS, MAX_ARGS, MAX_ENV, MAX_PATHS, MAX_EXPECT_LOADED = 128, 8, 64, 64, 16, 16
MAX_REQUIRE, MAX_COUNT = 8, 100_000
MAX_FILES = 16
MAX_CATALOG_BYTES = 4 * 1024 * 1024
SIZE_RE = re.compile(r"[1-9]\d{2,3}x[1-9]\d{2,3}")
SHA256_RE = re.compile(r"[0-9a-fA-F]{64}")

SPLIT_DIR = "DYLD_SHARED_CACHE_SPLIT_DIR"
SPLIT_POLICY = "DYLD_SHARED_CACHE_SPLIT_POLICY"
# Values are host paths (colon-separated lists allowed); the job passes paths.host_and_guest(value)["guest"].
PATH_ENV_NAMES = (SPLIT_DIR, SPLIT_POLICY, "DYLD_FALLBACK_FRAMEWORK_PATH", "DYLD_FALLBACK_LIBRARY_PATH")
# Only through arm prepend, so override_roots and the dangling-symlink check cannot be bypassed.
PREPEND_ONLY = ("DYLD_FRAMEWORK_PATH", "DYLD_LIBRARY_PATH", "DYLD_INSERT_LIBRARIES")
ENV_NAMES = PATH_ENV_NAMES + ("DYLD_PRINT_CACHE_POLICY", "DARLING_DISABLE_PTRAUTH", "DARLING_OSLOG_STDERR", "DARLING_CRASH_REPORT",
                              "DARLING_LAUNCHD_STDERR", "DARLING_APPKIT_BACKEND", "OBJC_PRINT_EXCEPTIONS",
                              "DARLING_DYLD_POLICY_LOG")
# The container mode: what start, shell and shutdown get. "default" sets neither, which leaves it to the build: a
# setuid root install runs as root, whatever is set; a Linux build that is not selects no mode and exits 1.
MODE_ENV = {"rootless": {"DARLING_ROOTLESS": "1"}, "nonroot": {"DARLING_NONROOT": "1"}, "default": {}}
ENGINE_OWNED = ("DPREFIX", "DARLING_INSTALL_PREFIX", "DARLING_ROOTLESS", "DARLING_NONROOT", "DARLING_DYLD_COLLECT_MISSING",
                "DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XAUTHORITY", "SWAYSOCK")


def _path(value, label, roots, check):
    """check is os.path.isdir, isfile or exists."""
    real = paths.resolve_within(fields.text(value, label), roots)
    if real is None or not check(real):
        kind = {os.path.isdir: "directory", os.path.isfile: "file"}.get(check, "path")
        raise RequestError(f"{label} must be an existing {kind} under: {', '.join(roots) or '(no root configured)'}; got {value}")
    return real


def _catalog(prefix, label):
    """The app records of the launcher catalog of the folder prefix; none when there is no catalog."""
    path = os.path.join(prefix, ".darling-launcher", "catalog.json")
    try:
        with os.fdopen(os.open(path, os.O_RDONLY | os.O_NONBLOCK), "rb") as handle:
            raw = handle.read(MAX_CATALOG_BYTES + 1) if stat.S_ISREG(os.fstat(handle.fileno()).st_mode) else None
        if raw is not None and len(raw) <= MAX_CATALOG_BYTES:
            records = json.loads(raw)["apps"]
            if isinstance(records, list) and all(isinstance(record, dict) for record in records):
                return records
    except (FileNotFoundError, NotADirectoryError):
        if not os.path.islink(path):
            return []
    except (OSError, ValueError, TypeError, KeyError, RecursionError, MemoryError):
        pass
    raise RequestError(f"{label}: cannot tell whether it is blocked, {path} cannot be read")


def _check_blocked(exe, label):
    """Refuses an executable in a bundle that the catalog of a prefix above it marks as blocked, and returns whether one
    marks its bundle as from the App Store. exe is resolved, and folders are compared as files, so another spelling of
    the path or a link does not help."""
    from_store = False
    above = [exe]
    while os.path.dirname(above[-1]) != above[-1]:
        above.append(os.path.dirname(above[-1]))
    for index in range(1, len(above)):
        for record in _catalog(above[index], label):
            blocked, store = "blocked" in record, record.get("origin") == "app-store"
            if not blocked and not store:
                continue
            try:
                bundle = os.stat(os.path.join(above[index], record["bundle"]))
            except FileNotFoundError:
                continue
            except (OSError, ValueError, TypeError, KeyError):
                if not blocked:  # only a block has to be certain
                    continue
                raise RequestError(f"{label}: cannot tell whether it is in a blocked app of {above[index]}")
            if any(os.path.samestat(bundle, os.stat(path)) for path in above[:index]):
                if blocked:
                    raise RequestError(f"{label} is in an app that the launcher never starts: {record.get('blocked')}")
                from_store = True
    return from_store


def _regex(value, label):
    regex = fields.text(value, label, high=verdict.MAX_REGEX_CHARS)
    try:
        re.compile(regex)
    except (re.error, RecursionError, OverflowError) as error:
        raise RequestError(f"{label} does not compile: {error}")
    return regex


def _required(value, label):
    """One entry of expect.require. Without count: some line matches. With it: exactly that many lines, 0 for none."""
    fields.mapping(value, label, ("regex", "count"), ("regex",))
    count = {"count": fields.number(value["count"], f"{label}.count", 0, MAX_COUNT)} if "count" in value else {}
    return {"regex": _regex(value["regex"], f"{label}.regex"), **count}


def _expect(value, label):
    fields.mapping(value, label, ("regex", "want", "rc", "require"), ("regex", "want"))
    require = [_required(item, f"{label}.require") for item in fields.items(value.get("require", []), f"{label}.require", MAX_REQUIRE)]
    return {"regex": _regex(value["regex"], f"{label}.regex"), "want": fields.text(value["want"], f"{label}.want", high=64),
            "rc": fields.number(value.get("rc", 0), f"{label}.rc", 0, 255), **({"require": require} if require else {})}


def _env(value, label, config, session=()):
    """A None value leaves the variable out, whatever an outer level set. session: names only the session can have."""
    if not isinstance(value, dict) or len(value) > MAX_ENV:
        raise RequestError(f"{label} must be an object of at most {MAX_ENV} variables")
    roots = config.override_roots + config.app_roots + config.install_roots + (config.mount_root,)
    result = {}
    for name, text in value.items():
        if name in ENGINE_OWNED or str(name).startswith("GUEST_"):
            raise RequestError(f"{label}: {name} is set by the engine or the gate and cannot be requested")
        if name in PREPEND_ONLY:
            raise RequestError(f"{label}: {name} can only be set through an arm's prepend")
        if name not in ENV_NAMES + config.extra_env_names:
            raise RequestError(f"{label}: {name!r} is not an allowed variable")
        if name in session:
            raise RequestError(f"{label}: {name} belongs to the session, so it cannot be set per app")
        if text is None:
            result[name] = None
            continue
        text = fields.text(text, f"{label}.{name}", low=0)
        if name in PATH_ENV_NAMES:
            guest = paths.FALLBACK_NAMES if name in paths.FALLBACK_NAMES else ()
            parts = [part if guest and paths.is_guest_path(part) else _path(part, f"{label}.{name}", roots, os.path.exists)
                     for part in text.split(":")]
            if any(":" in part for part in parts):
                raise RequestError(f"{label}.{name} resolves to a path containing ':'")
            text = ":".join(parts)
        result[name] = text
    return result


def _loaded(value, label):
    loaded = []
    for item in fields.items(value, label, MAX_EXPECT_LOADED):
        fields.mapping(item, label, ("name", "path", "source"), ("name",))
        if ("path" in item) == ("source" in item):
            raise RequestError(f"{label} needs either path or source")
        if "source" in item:
            # dyld's policy lines name install paths, and libraries of one file name are not the same library.
            name = fields.text(item["name"], f"{label}.name")
            if not name.startswith("/") or os.path.normpath(name) != name:
                raise RequestError(f"{label}.name must be a normalized absolute install path")
            loaded.append({"name": name, "source": fields.choice(item["source"], f"{label}.source", ("cache",))})
            continue
        path = fields.text(item["path"], f"{label}.path")
        if not path.startswith("/") or os.path.normpath(path) != path:
            raise RequestError(f"{label}.path must be a normalized absolute host path")
        loaded.append({"name": fields.text(item["name"], f"{label}.name", high=255), "path": path})
    return loaded


def file_roots(config, dprefix):
    """Where an app's files may be."""
    return config.app_roots + config.override_roots + config.install_roots + (config.mount_root, dprefix)


def _files(value, label, roots):
    """The paths stay as given: the job resolves them again, so a link that is pointed elsewhere is noticed."""
    files = []
    for item in fields.items(value, label, MAX_FILES):
        fields.mapping(item, label, ("path", "sha256"), ("path", "sha256"))
        _path(item["path"], f"{label}.path", roots, os.path.isfile)
        files.append({"path": item["path"], "sha256": _sha256(item["sha256"], f"{label}.sha256")})
    return files


def _sha256(value, label):
    if not isinstance(value, str) or not SHA256_RE.fullmatch(value):
        raise RequestError(f"{label} must be 64 hex digits")
    return value.lower()


def _prepend(value, label, config):
    """The resolved directories and files, the frameworks they override and why they must not be used, or None."""
    fields.mapping(value, label, ("framework", "library", "insert"))
    resolved, overrides, invalid = {}, [], None
    for key, check in (("framework", os.path.isdir), ("library", os.path.isdir), ("insert", os.path.isfile)):
        items = fields.items(value.get(key, []), f"{label}.{key}", MAX_PATHS)
        resolved[key] = [_path(p, f"{label}.{key}", config.override_roots, check) for p in items]
        if any(":" in p for p in resolved[key]):
            raise RequestError(f"{label}.{key} paths must not contain ':'")
    for directory in resolved["framework"]:
        found, reason = paths.inspect_frameworks(directory)
        overrides += found
        invalid = invalid or reason
    return resolved, overrides, invalid


def _app(value, label, config, dprefix, taken):
    fields.mapping(value, label, ("id", "exe", "args", "bound_s", "expect", "expect_loaded", "separate_stderr",
                           "fail_on_child_crash", "sha256", "env", "prepend",
                           "files", "display", "screenshot_on"),
                   ("id", "exe", "bound_s"))
    exe = _path(value["exe"], f"{label}.exe", config.app_roots + (config.mount_root, dprefix), os.path.isfile)
    if not os.access(exe, os.X_OK):
        raise RequestError(f"{label}.exe is not executable: {exe}")
    from_store = _check_blocked(exe, f"{label}.exe")
    sha256 = None
    if "sha256" in value:
        sha256 = _sha256(value["sha256"], f"{label}.sha256")
        changed = evidence.changed_file(exe, sha256)
        if changed:
            raise RequestError(f"{label}.exe: {changed}")
    # Keys only when asked for: a request without them stays what it was.
    own = {"origin": "app-store"} if from_store else {}  # taken now: the guest can change the catalog later
    if "env" in value:
        own["env"] = _env(value["env"], f"{label}.env", config, session=("DARLING_LAUNCHD_STDERR",))
    if "prepend" in value:
        own["prepend"], own["overrides"], invalid = _prepend(value["prepend"], f"{label}.prepend", config)
        if invalid:
            own["invalid_reason"] = invalid
    if "files" in value:
        own["files"] = _files(value["files"], f"{label}.files", file_roots(config, dprefix))
    if "screenshot_on" in value:
        own["screenshot_on"] = fields.text(value["screenshot_on"], f"{label}.screenshot_on", high=200)
    return {**own, "id": fields.name(value["id"], f"{label}.id", taken), "exe": exe, "sha256": sha256,
            "display": fields.choice(value.get("display", "wayland"), f"{label}.display", ("wayland", "x11")),
            "args": [fields.text(a, f"{label}.args", low=0) for a in fields.items(value.get("args", []), f"{label}.args", MAX_ARGS)],
            "bound_s": fields.number(value["bound_s"], f"{label}.bound_s", 10, 3600),
            "separate_stderr": fields.flag(value.get("separate_stderr", False), f"{label}.separate_stderr"),
            "fail_on_child_crash": fields.flag(value.get("fail_on_child_crash", False), f"{label}.fail_on_child_crash")}


def _per_app(value, label, base, parse):
    """base ({app id: value}) with this arm's overrides applied."""
    if not isinstance(value, dict) or set(value) - set(base):
        raise RequestError(f"{label} must be an object keyed by app id")
    return {**base, **{app: parse(v, f"{label}.{app}") for app, v in value.items()}}


def _arm(value, label, config, env, expect, loaded, taken):
    fields.mapping(value, label, ("name", "env", "prepend", "expect", "expect_loaded", "session"), ("name",))
    resolved, overrides, invalid = _prepend(value.get("prepend", {}), f"{label}.prepend", config)
    merged = _per_app(value.get("expect", {}), f"{label}.expect", expect, _expect)
    return {"name": fields.name(value["name"], f"{label}.name", taken),
            "session": fields.choice(value.get("session", "shared"), f"{label}.session", ("shared", "per_app")),
            "env": {k: v for k, v in {**env, **_env(value.get("env", {}), f"{label}.env", config)}.items() if v is not None},
            "prepend": resolved, "overrides": overrides, "invalid_reason": invalid,
            "expect": {app: v for app, v in merged.items() if v is not None},
            "expect_loaded": _per_app(value.get("expect_loaded", {}), f"{label}.expect_loaded", loaded, _loaded)}


def _display(value):
    fields.mapping(value, "display", ("mode", "size", "screenshots"))
    mode = fields.choice(value.get("mode", "headless"), "display.mode", ("headless", "none"))
    size = value.get("size", "1280x720")
    if not isinstance(size, str) or not SIZE_RE.fullmatch(size):
        raise RequestError("display.size must look like 1280x720")
    screenshots = fields.flag(value.get("screenshots", mode == "headless"), "display.screenshots")
    if screenshots and mode == "none":
        raise RequestError("display.screenshots needs display.mode headless")
    return {"mode": mode, "size": size, "screenshots": screenshots}


def _check_displays(apps, arms, display):
    headless = display["mode"] == "headless"
    for app in apps:
        if app["display"] == "x11" and not headless:
            raise RequestError(f"app {app['id']}: display x11 needs display.mode headless")
        if "screenshot_on" in app and not display["screenshots"]:
            raise RequestError(f"app {app['id']}: screenshot_on needs display.screenshots")
        for arm in arms if headless else ():
            # The display sets it, so a different value in env would be overridden without a word.
            backend = {**arm["env"], **app.get("env", {})}.get("DARLING_APPKIT_BACKEND")
            if backend is not None and backend != app["display"]:
                raise RequestError(f"app {app['id']} in arm {arm['name']}: env DARLING_APPKIT_BACKEND is {backend!r} "
                                   f"but its display is {app['display']!r}")


def validate(raw, config):
    try:
        size = len(json.dumps(raw))
    except (TypeError, ValueError, RecursionError):
        raise RequestError("the request must be plain JSON")
    if size > MAX_REQUEST_BYTES:
        raise RequestError(f"the request is {size} bytes, over the limit of {MAX_REQUEST_BYTES}")
    fields.mapping(raw, "request", ("slot", "install", "max_wait_s", "collect_missing", "apps", "env", "arms", "display", "mode"),
            ("slot", "install", "apps"))
    slot = _path(raw["slot"], "slot", config.slot_roots, os.path.isdir)
    dprefix = slot + "/dprefix"
    if os.path.islink(dprefix):
        raise RequestError(f"refusing symlinked dprefix {dprefix}")
    install = _path(raw["install"], "install", config.install_roots, os.path.isdir)
    if not os.access(install + "/bin/darling", os.X_OK):
        raise RequestError(f"install has no executable bin/darling: {install}")
    try:
        nightly.check(nightly.data_dirs(config.data_dir, os.environ.get("HOME")), install + "/bin/darling")
    except nightly.Refused as error:
        raise RequestError(str(error))
    if not paths.shutdown_is_scoped(install + "/bin/darling"):
        raise RequestError(f"refusing {install}: its `darling shutdown` may signal every darlingserver of this user")
    mode = fields.choice(raw.get("mode", "rootless"), "mode", tuple(MODE_ENV))
    if mode != "rootless" and nightly.locate(nightly.data_dirs(config.data_dir, os.environ.get("HOME")), install + "/bin/darling")[0]:
        raise RequestError(f"mode: a nightly runs rootless only, got {mode}")  # as the launcher runs it (launchenv.h)
    conflict = paths.mode_conflict(dprefix, mode, install + "/bin/darling")
    if conflict:
        raise RequestError(conflict)
    apps, expect, loaded = [], {}, {}
    for index, value in enumerate(fields.items(raw["apps"], "apps", MAX_APPS, 1)):
        label = f"apps[{index}]"
        app = _app(value, label, config, dprefix, {a["id"] for a in apps})
        expect[app["id"]] = _expect(value["expect"], f"{label}.expect") if "expect" in value else None
        loaded[app["id"]] = _loaded(value.get("expect_loaded", []), f"{label}.expect_loaded")
        apps.append(app)
    env = _env(raw.get("env", {}), "env", config)
    if None in env.values():
        raise RequestError("env: null only leaves out what an outer level set; drop the variable instead")
    arms = []
    for index, value in enumerate(fields.items(raw.get("arms", [{"name": "default"}]), "arms", MAX_ARMS, 1)):
        arms.append(_arm(value, f"arms[{index}]", config, env, expect, loaded, {a["name"] for a in arms}))
    bounds = len(arms) * sum(app["bound_s"] for app in apps)
    if bounds > config.max_run_s:
        raise RequestError(f"the bounds add up to {bounds} s ({len(arms)} arm(s) x apps), over limits.max_run_s "
                           f"{config.max_run_s}: split the apps or arms into several runs, or lower bound_s")
    display = _display(raw.get("display", {}))
    _check_displays(apps, arms, display)
    return {"slot": slot, "dprefix": dprefix, "install": install, "apps": apps, "arms": arms, "mode": mode,
            "max_wait_s": fields.number(raw.get("max_wait_s", 7200), "max_wait_s", 1, 86400),
            "collect_missing": fields.flag(raw.get("collect_missing", False), "collect_missing"),
            "display": display}
