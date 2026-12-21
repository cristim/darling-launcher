# SPDX-License-Identifier: GPL-3.0-or-later
"""Applies an app's expect {regex, want} to its log, with bounded input and time. Main thread only (SIGALRM)."""
import re
import signal

MAX_REGEX_CHARS = 200
MAX_LOG_CHARS = 1024 * 1024  # only the tail of a longer log is searched
MAX_LINE_CHARS = 2048
CONTEXT_LINES = 20
TIME_LIMIT_S = 5.0


class PatternTooSlow(Exception):
    pass


def _expired(signum, frame):
    raise PatternTooSlow("expect pattern too slow")


def evaluate(expect, log_text):
    """The last matching line wins. The verdict is the regex's first group, or the whole match without one.
    context is the CONTEXT_LINES lines ending at that line, or the end of the log when nothing matched."""
    previous = signal.signal(signal.SIGALRM, _expired)
    signal.setitimer(signal.ITIMER_REAL, TIME_LIMIT_S)
    try:
        return _search(re.compile(expect["regex"]), expect["want"], log_text)
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


def _search(pattern, want, log_text):
    lines = [line[:MAX_LINE_CHARS] for line in log_text[-MAX_LOG_CHARS:].splitlines()]
    verdict, end = None, len(lines)
    for index in range(len(lines) - 1, -1, -1):
        match = pattern.search(lines[index])
        if match:
            verdict, end = match.group(1 if pattern.groups else 0), index + 1
            break
    return {"verdict": verdict, "expectation_met": verdict == want, "context": lines[max(0, end - CONTEXT_LINES):end]}
