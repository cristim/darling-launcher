#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Command line: rebuild one component of a nightly and stage it as an override. Runs under python3 -I."""
import argparse
import json
import os
import sys

sys.path.append(os.path.dirname(os.path.realpath(__file__)))
from darling_fix import FixError, build, sandbox as contract  # noqa: E402


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name, text in (("nightly", "unpacked nightly (the directory holding opt/)"),
                       ("source", "configured Darling source tree"), ("build", "its ninja build directory"),
                       ("image", "guest path of the image to rebuild"), ("out", "empty output directory")):
        parser.add_argument(f"--{name}", required=True, help=text)
    trust = parser.add_mutually_exclusive_group()
    trust.add_argument("--bwrap", action="store_true", help="confine each compile, link and sign step")
    trust.add_argument("--sandbox", help="JSON array: your own confining command instead; it is probed first")
    trust.add_argument("--unedited-source", action="store_true", help="run unconfined; only for unedited source")
    parser.add_argument("--adhoc-sign", help="default: src/buildtools/adhoc-sign in the build directory")
    parser.add_argument("--ninja", default="ninja")
    parser.add_argument("--timeout", type=int, default=600, help="seconds per command")
    args = parser.parse_args(argv)
    try:
        sandbox = json.loads(args.sandbox) if args.sandbox else []
        if not isinstance(sandbox, list) or not all(isinstance(a, str) for a in sandbox):
            raise ValueError("not a list of strings")
    except ValueError as error:
        parser.error(f"--sandbox: {error}")
    try:
        result = build.build(args.nightly, args.source, args.build, args.image, args.out,
                             contract.bubblewrap if args.bwrap else sandbox,
                             args.unedited_source, args.ninja, args.adhoc_sign, args.timeout)
    except FixError as error:
        print(f"darling-fix: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
