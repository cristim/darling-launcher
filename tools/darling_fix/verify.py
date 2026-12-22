# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare a rebuilt image with the nightly's."""
from . import macho

_COMPARED = (("loads", "LC_LOAD_DYLIB"), ("reexports", "LC_REEXPORT_DYLIB"), ("exports", "export"),
             ("rpaths", "LC_RPATH"))


def compare(nightly_binary, built):
    """(failures, notes). Anything the nightly's slice of the same architecture has that the new one lacks is a failure."""
    new = macho.read(built)
    if len(new) != 1:
        return ["the new image is universal, expected one architecture"], []
    new = new[0]
    slices = macho.read(nightly_binary)
    old = next((i for i in slices if i.cputype == new.cputype), None)
    if old is None:
        return ["architecture differs from the nightly's"], []
    failures, notes = [], []
    others = [f"0x{i.cputype:08x}" for i in slices if i.cputype != new.cputype]
    if others:
        notes.append(f"the override lacks the nightly's other architectures (cputype {', '.join(others)})")
    if (old.cpusubtype, old.filetype) != (new.cpusubtype, new.filetype):
        failures.append("architecture subtype or file type differs from the nightly's")
    if old.install_name != new.install_name:
        failures.append(f"install name is {new.install_name}, the nightly's is {old.install_name}")
    if new.compat_version < old.compat_version:
        failures.append(f"compatibility version {new.compat_version:#x} is lower than the nightly's {old.compat_version:#x}")
    for field, label in _COMPARED:
        before, after = set(getattr(old, field)), set(getattr(new, field))
        failures += [f"lost {label} {name}" for name in sorted(before - after)]
        notes += [f"new {label} {name}" for name in sorted(after - before)]
    return failures, notes
