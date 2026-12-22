# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuild one component of a Darling nightly from a configured source tree and stage it as an override."""


class FixError(Exception):
    """A refusal or a failure. The message names what was refused and why."""
