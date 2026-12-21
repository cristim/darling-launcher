# SPDX-License-Identifier: GPL-3.0-or-later
"""Primitive checks of the run request: each returns the value or raises RequestError naming the field."""
import re

MAX_STRING = 4096
NAME_RE = re.compile(r"(?!.*\.\.)[A-Za-z0-9][A-Za-z0-9._-]{0,63}")


class RequestError(Exception):
    pass


def mapping(value, label, allowed, required=()):
    if not isinstance(value, dict):
        raise RequestError(f"{label} must be an object")
    unknown = sorted(map(str, set(value) - set(allowed)))
    if unknown:
        raise RequestError(f"{label}: unknown key(s) {', '.join(unknown)}")
    missing = [key for key in required if key not in value]
    if missing:
        raise RequestError(f"{label}: missing {', '.join(missing)}")
    return value


def items(value, label, high, low=0):
    if not isinstance(value, list) or not low <= len(value) <= high:
        raise RequestError(f"{label} must be a list of {low} to {high} items")
    return value


def text(value, label, low=1, high=MAX_STRING):
    if not isinstance(value, str) or not low <= len(value) <= high or any(ord(c) < 32 or ord(c) == 127 for c in value):
        raise RequestError(f"{label} must be a string of {low} to {high} characters without control characters")
    return value


def number(value, label, low, high):
    if type(value) is not int or not low <= value <= high:
        raise RequestError(f"{label} must be an integer from {low} to {high}")
    return value


def flag(value, label):
    if type(value) is not bool:
        raise RequestError(f"{label} must be true or false")
    return value


def choice(value, label, choices):
    if value not in choices:
        raise RequestError(f"{label} must be one of {', '.join(choices)}")
    return value


def name(value, label, taken):
    if not isinstance(value, str) or not NAME_RE.fullmatch(value) or value in taken:
        raise RequestError(f"{label} must be a unique name of letters, digits and . _ - (at most 64, no '..')")
    return value
