#!/usr/bin/env python3
"""A fake `darling`: `shell /bin/bash GUEST_SH SPEC` runs guest.sh on the host; with DPREFIX set it first leaves a
fake darlingserver behind, as the real one does, which `shutdown` kills.

/Volumes/SystemRoot is stripped from the arguments and the spec (into SPEC.host).
FAKE_DARLING_LOG, if set, gets one line per call: DPREFIX ("-" when unset), a tab and the arguments.
"""
import os
import signal
import subprocess
import sys

ROOT = "/Volumes/SystemRoot"


def server_file():
    return os.path.join(os.environ.get("DPREFIX", "/nonexistent"), ".fake-server.pid")


def start_server():
    if os.path.isdir(os.environ.get("DPREFIX", "/nonexistent")):
        server = subprocess.Popen(["darlingserver", "-c", "import time; time.sleep(60)"], executable=sys.executable,
                                  stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  start_new_session=True)
        with open(server_file(), "w") as f:
            f.write(str(server.pid))


def stop_server():
    try:
        with open(server_file()) as f:
            pid = int(f.read())
        with open(f"/proc/{pid}/cmdline", "rb") as f:
            if f.read().startswith(b"darlingserver\0"):
                os.kill(pid, signal.SIGKILL)
    except (OSError, ValueError):
        pass


def main(argv):
    log = os.environ.get("FAKE_DARLING_LOG")
    if log:
        with open(log, "a") as f:
            f.write(os.environ.get("DPREFIX", "-") + "\t" + " ".join(argv) + "\n")
    if argv == ["shutdown"]:
        stop_server()
        return 0
    if len(argv) == 4 and argv[:2] == ["shell", "/bin/bash"]:
        script, spec = (a.removeprefix(ROOT) for a in argv[2:])
        with open(spec, "rb") as f:
            data = f.read()
        with open(spec + ".host", "wb") as f:
            f.write(data.replace(ROOT.encode() + b"/", b"/"))
        start_server()
        os.execv("/bin/bash", ["bash", script, spec + ".host"])
    print(f"fake darling: unsupported {argv}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
