# SPDX-License-Identifier: GPL-3.0-or-later
"""Run one command without a shell, with a fixed environment, a time limit and an output limit."""
import os
import selectors
import signal
import subprocess
import time

from . import FixError

OUTPUT_LIMIT = 16 << 20


def run(argv, cwd, scratch, sandbox=(), timeout=600, limit=OUTPUT_LIMIT):
    """The combined output of argv. scratch is the only home and temporary directory the command is told about."""
    env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "HOME": scratch, "TMPDIR": scratch}
    name = os.path.basename(argv[0])
    try:
        process = subprocess.Popen([*sandbox, *argv], cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    except OSError as error:
        raise FixError(f"cannot run {name}: {error.strerror}")
    output, deadline = bytearray(), time.monotonic() + timeout
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(process.stdout, selectors.EVENT_READ)
            while True:
                left = deadline - time.monotonic()
                if left <= 0 or not selector.select(left):
                    raise FixError(f"{name} exceeded the time limit of {timeout} s")
                chunk = os.read(process.stdout.fileno(), 65536)
                if not chunk:
                    break
                output += chunk
                if len(output) > limit:
                    raise FixError(f"{name} exceeded the output limit of {limit} bytes")
        try:
            status = process.wait(max(0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            raise FixError(f"{name} exceeded the time limit of {timeout} s")
    finally:
        # the group, so nothing the command started outlives it
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()
        process.stdout.close()
    text = output.decode("utf-8", "replace")
    if status:
        raise FixError(f"{name} failed with status {status}:\n{text[-4000:]}")
    return text
