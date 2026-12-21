#!/usr/bin/env python3
"""A fake `darling`: `shell /bin/bash GUEST_SH SPEC` runs guest.sh on the host, `shutdown` succeeds.

/Volumes/SystemRoot is stripped from the arguments and the spec (into SPEC.host).
FAKE_DARLING_LOG, if set, gets one line per call.
"""
import os
import sys

ROOT = "/Volumes/SystemRoot"


def main(argv):
    log = os.environ.get("FAKE_DARLING_LOG")
    if log:
        with open(log, "a") as f:
            f.write(" ".join(argv) + "\n")
    if argv == ["shutdown"]:
        return 0
    if argv == ["--version"]:
        print("fake darling")
        return 0
    if len(argv) == 4 and argv[:2] == ["shell", "/bin/bash"]:
        script, spec = (a.removeprefix(ROOT) for a in argv[2:])
        with open(spec, "rb") as f:
            data = f.read()
        with open(spec + ".host", "wb") as f:
            f.write(data.replace(ROOT.encode() + b"/", b"/"))
        os.execv("/bin/bash", ["bash", script, spec + ".host"])
    print(f"fake darling: unsupported {argv}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
