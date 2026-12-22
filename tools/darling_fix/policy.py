# SPDX-License-Identifier: GPL-3.0-or-later
"""Which images may be rebuilt as an override."""
import posixpath
import re

from . import FixError, macho, nightly

_BOOT = ("darlingserver", "mldr", "mldr32", "mldr64")


def _refuse_by_name(image):
    name = posixpath.basename(image)
    if not image.startswith("/") or any(p in (".", "..") for p in image.split("/")):
        raise FixError(f"refused {image!r}: not a normalized absolute guest path")
    if "dyld_shared_cache" in image or image.startswith(("/System/Cryptexes/", "/private/preboot/")):
        raise FixError(f"refused {image}: it comes from an Apple shared cache or cryptex")
    if image.startswith(("/Volumes/", "/System/Volumes/")):
        raise FixError(f"refused {image}: it is on a mounted volume, not part of the nightly")
    if ".app/" in image:
        raise FixError(f"refused {image}: images bundled with an application are not Darling components")
    if name == "darlingserver":
        raise FixError(f"refused {image}: darlingserver is the host server and cannot be overridden")
    if name in _BOOT:
        raise FixError(f"refused {image}: mldr is the host Mach-O loader and cannot be overridden")
    if name == "darling" and posixpath.basename(posixpath.dirname(image)) == "bin":
        raise FixError(f"refused {image}: this is the darling launcher")
    if name == "dyld":
        raise FixError(f"refused {image}: dyld loads the overrides and cannot be overridden by them")
    if image.startswith("/usr/lib/system/"):
        raise FixError(f"refused {image}: /usr/lib/system libraries are part of libSystem")
    if re.fullmatch(r"libSystem(\.B)?\.dylib", name):
        raise FixError(f"refused {image}: libSystem is needed before an override can apply")


def check(nightly_dir, image):
    """The canonical guest path of an image that may be rebuilt."""
    _refuse_by_name(image)
    canonical = nightly.resolve(nightly_dir, image)
    if canonical is None:
        raise FixError(f"refused {image}: it is absent from the nightly")
    _refuse_by_name(canonical)
    if any(slice_.arm64e for slice_ in macho.read(nightly.root(nightly_dir) + canonical)):
        raise FixError(f"refused {image}: it is arm64e, which this step cannot rebuild")
    return canonical
