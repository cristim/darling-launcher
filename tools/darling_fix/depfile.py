# SPDX-License-Identifier: GPL-3.0-or-later
"""Read the files a compile read from its clang -MD output. The file is compiler output, so untrusted: it is
read with limits and only its names are used."""
import os
import re
import stat

from . import FixError

LIMIT = 4 << 20
_PATH_LIMIT = 4096
# clang writes a space as "\ " (doubling backslashes before it), "#" as "\#" and "$" as "$$"
_NAME = re.compile(r"(?:(?<!\\)\\+ |\\#|\$\$|\S)+")
_SPACE = re.compile(r"(?<!\\)(\\+) ")


def _names(line):
    return [_SPACE.sub(lambda m: "\\" * (len(m[1]) // 2) + " ", name).replace("\\#", "#").replace("$$", "$")
            for name in _NAME.findall(line)]


def read(path, base):
    """The real paths of the prerequisites in the dependency file path, resolved against base."""
    def refuse(why):
        raise FixError(f"refused the dependency file {os.path.basename(path)}: {why}")

    try:
        with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as stream:
            if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
                refuse("it is not a regular file")
            data = stream.read(LIMIT + 1)
    except OSError as error:
        refuse(error.strerror)
    if len(data) > LIMIT or b"\0" in data:
        refuse("it is too large or not text")
    text = data.decode("utf-8", "surrogateescape").replace("\\\r\n", " ").replace("\\\n", " ")
    found = set()
    for line in filter(str.strip, text.split("\n")):
        names = _names(line)
        colon = next((i for i, name in enumerate(names) if name.endswith(":")), None)
        if colon is None:
            refuse("a line is not a rule")
        for name in names[colon + 1:]:
            if len(name) > _PATH_LIMIT:
                refuse("a name is too long")
            found.add(name)
    try:
        return {os.path.realpath(os.path.join(base, name)) for name in found}
    except (OSError, ValueError) as error:
        refuse(f"a name cannot be resolved: {error}")
