# SPDX-License-Identifier: GPL-3.0-or-later
"""Applies an app's expect {regex, want, require?} to its log, with bounded input and time. Main thread only (SIGALRM)."""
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


def evaluate(expect, log_text, cut=False):
    """The last matching line wins. The verdict is the regex's first group, or the whole match without one.
    context is the CONTEXT_LINES lines ending at that line, or the end of the log when nothing matched.
    Every entry of require must hold too, see _require. cut: the caller already dropped some of the output."""
    previous = signal.signal(signal.SIGALRM, _expired)
    signal.setitimer(signal.ITIMER_REAL, TIME_LIMIT_S)
    try:
        result = _search(re.compile(expect["regex"]), expect["want"], log_text)
        if expect.get("require"):
            _require(result, expect["require"], log_text, cut)
        return result
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


def _lines(log_text):
    return [line[:MAX_LINE_CHARS] for line in log_text[-MAX_LOG_CHARS:].splitlines()]


def _require(result, require, log_text, cut):
    """Sets require_failed to what does not hold, which fails the expectation. A count (none, too) says nothing about
    output that was cut: an expectation that would be met then sets require_undecided instead."""
    lines = _lines(log_text)
    for item in require:
        pattern, count = re.compile(item["regex"]), item.get("count")
        found = sum(1 for line in lines if pattern.search(line))
        if found == 0 if count is None else found != count:
            wanted = "at least one" if count is None else count
            result.update(expectation_met=False, require_failed=f"{found} line(s) match {item['regex']!r}, required {wanted}")
            return
    cut = cut or len(log_text) > MAX_LOG_CHARS or any(len(line) > MAX_LINE_CHARS for line in log_text.splitlines())
    if result["expectation_met"] and cut and any("count" in item for item in require):
        result.update(expectation_met=False, require_undecided="the output was cut, so matching lines cannot be counted")


def _search(pattern, want, log_text):
    lines = _lines(log_text)
    verdict, end = None, len(lines)
    for index in range(len(lines) - 1, -1, -1):
        match = pattern.search(lines[index])
        if match:
            verdict, end = match.group(1 if pattern.groups else 0), index + 1
            break
    return {"verdict": verdict, "expectation_met": verdict == want, "context": lines[max(0, end - CONTEXT_LINES):end]}
