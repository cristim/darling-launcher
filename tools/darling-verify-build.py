#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Command line: build one library of a nightly without and with a patch, to compare them. Runs under python3 -I."""
import argparse
import json
import os
import sys

sys.path.append(os.path.dirname(os.path.realpath(__file__)))
from darling_fix import FixError, patched, sandbox  # noqa: E402

ARGUMENTS = (("nightly", "unpacked nightly (the directory holding opt/)"), ("source", "configured Darling source tree"),
             ("build", "its ninja build directory"), ("clone", "clean clone of the patched repository"),
             ("repository", "owner/name of that repository"), ("base", "commit the patch was made against"),
             ("patch", "the patch file"), ("tree", "id of the tree the patch has to give"),
             ("image", "guest path of the library to rebuild"), ("out", "output directory, created here"))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name, text in ARGUMENTS:
        parser.add_argument(f"--{name}", required=True, help=text)
    args = parser.parse_args(argv)
    try:
        result = patched.build_arms(args.nightly, args.source, args.build, args.clone, args.repository, args.base,
                                    args.patch, args.tree, args.image, args.out, sandbox.bubblewrap)
    except FixError as error:
        print(f"darling-verify-build: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
