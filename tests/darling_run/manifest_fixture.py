# SPDX-License-Identifier: GPL-3.0-or-later
"""Records a fake nightly's files as its installation does. test_manifest.py holds the format to what C++ wrote."""
import hashlib
import json
from pathlib import Path

from darling_run import manifest


def _line(content):
    return (json.dumps(content, sort_keys=True, separators=(",", ":")) + "\n").encode()


def record(data, nightly):
    """Writes the manifest of the nightly in data and its digest into the receipt."""
    root = Path(data, "runtimes", nightly)
    walk = manifest._Walk(lambda entry: True, lambda: False)
    body, digest, count = _line({"format": manifest.FORMAT, "version": manifest.VERSION}), hashlib.sha256(), 0
    for entry in walk.tree(root / "opt/darling/libexec/darling"):
        digest.update(manifest.shipped(entry))
        body += _line({**json.loads(manifest.shipped(entry)), "size": entry.size, "mtime": entry.mtime,
                       "ctime": entry.ctime, "inode": entry.inode})
        count += 1
    assert not walk.problems, walk.problems
    Path(f"{root}.manifest").write_bytes(body + _line({"entries": count, "sha256": hashlib.sha256(body).hexdigest()}))
    receipt = root / "nightly-receipt.json"
    held = json.loads(receipt.read_text()) if receipt.exists() else {}
    receipt.write_text(json.dumps({**held, "manifest_sha256": digest.hexdigest()}))
