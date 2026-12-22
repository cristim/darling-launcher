# SPDX-License-Identifier: GPL-3.0-or-later
"""Guest image -> link target, source files and owning repositories, from build.ninja and .gitmodules."""
import configparser
import os
import re
from dataclasses import dataclass

from . import FixError

SUPERPROJECT = "darlinghq/darling"
_TOKEN = re.compile(r"(?:\$.|[^ $:|\n])+|\|\||\||:")
# an empty library that only stands in for a Swift overlay, so that a framework can re-export it
_PLACEHOLDER = re.compile(r"libswift\w+_placeholder\.dylib")
_INSTALL = re.compile(r"-Wl,-(?:dylib_)?install_name,([^\s,]+)")


@dataclass(frozen=True)
class Target:
    output: str  # as written in build.ninja
    inputs: tuple  # explicit inputs of the link statement


class Index:
    def __init__(self, build):
        self.targets = {}  # install name -> [Target]
        self.outputs = {}  # link output -> install name
        self.sources = {}  # object -> source
        self.placeholders = set()  # install names that have a placeholder
        self.flags = {}  # link output -> its LINK_FLAGS line
        path = os.path.join(build, "build.ninja")
        try:
            with open(path, encoding="utf-8", errors="surrogateescape") as stream:
                self._read(stream)
        except OSError as error:
            raise FixError(f"cannot read {path}: {error.strerror}")

    def _read(self, lines):
        link, pending, lipos = None, "", []
        for line in lines:
            line = pending + line.rstrip("\n")
            # an odd number of trailing dollars continues the line
            if (len(line) - len(line.rstrip("$"))) % 2:
                pending = line[:-1]
                continue
            pending = ""
            if line.startswith("build "):
                link = None
                if ".lipo-stamp" in line and "CUSTOM_COMMAND" in line:
                    lipos.append(line[6:])
                elif "_LINKER__" in line or "_COMPILER__" in line:
                    link = self._statement(line[6:])
            elif link and line.lstrip().startswith("LINK_FLAGS ="):
                found = _INSTALL.search(line)
                if found:
                    self.outputs[link.output] = found.group(1)
                    self.flags[link.output] = line
                    # circular-dependency placeholders carry the install name of the real library
                    if _PLACEHOLDER.fullmatch(os.path.basename(link.output)):
                        self.placeholders.add(found.group(1))
                    elif "_firstpass" not in link.output:
                        self.targets.setdefault(found.group(1), []).append(link)
        for text in lipos:
            self._lipo(text)

    def _lipo(self, text):
        """A universal file that others link against stands for the thin link outputs it is made of."""
        outputs, _, inputs = text.partition(": CUSTOM_COMMAND ")
        thin = [self.outputs[i] for i in _TOKEN.findall(inputs.split("|")[0]) if i in self.outputs]
        for output in _TOKEN.findall(outputs.split("|")[0]):
            if thin and not output.endswith(".lipo-stamp"):
                self.outputs[output] = thin[0]

    def _statement(self, text):
        tokens = [re.sub(r"\$(.)", r"\1", t) for t in _TOKEN.findall(text)]
        if ":" not in tokens:
            return None
        colon = tokens.index(":")
        outputs, rule, inputs = tokens[:colon], tokens[colon + 1], []
        for token in tokens[colon + 2:]:
            if token in ("|", "||"):
                break
            inputs.append(token)
        if "_COMPILER__" in rule and inputs:
            self.sources[outputs[0]] = inputs[0]
            return None
        return Target(outputs[0], tuple(inputs)) if "_LINKER__" in rule else None

    def find(self, install_name):
        found = self.targets.get(install_name, [])
        if not found and install_name in self.placeholders:
            raise FixError(f"{install_name}: this Swift overlay cannot be rebuilt yet, the build tree has only an empty "
                           "placeholder for it")
        if len(found) != 1:
            listed = ", ".join(t.output for t in found) or "none"
            raise FixError(f"{install_name}: need exactly one link target, found {len(found)}: {listed}")
        return found[0]


def _repository(url):
    relative = re.fullmatch(r"\.\./([\w-][\w.-]*?)(\.git)?/?", url)
    if relative:
        return "darlinghq/" + relative.group(1)
    hosted = re.fullmatch(r"(?:https://github\.com/|git@github\.com:)([\w-][\w.-]*/[\w-][\w.-]*?)(\.git)?/?", url)
    if hosted:
        return hosted.group(1)
    raise FixError(f"cannot tell the repository of submodule URL {url!r}")


def submodules(source):
    """{path: url} from the superproject's .gitmodules."""
    parser = configparser.ConfigParser(interpolation=None, strict=False)
    path = os.path.join(source, ".gitmodules")
    try:
        with open(path, encoding="utf-8") as stream:
            parser.read_file(stream)
        return {parser[s]["path"]: parser[s]["url"] for s in parser.sections()}
    except (OSError, ValueError, configparser.Error, KeyError) as error:
        raise FixError(f"cannot read {path}: {error}")


def owners(index, target, source, build):
    """({repository: [paths relative to the superproject]}, [generated files]) for a target's sources."""
    modules = submodules(source)
    source, build = os.path.realpath(source), os.path.realpath(build)
    repos, generated = {}, []
    objects = [i for i in target.inputs if i.endswith(".o")]
    if not objects:
        raise FixError(f"{target.output}: the link statement names no object files")
    for obj in objects:
        if obj not in index.sources:
            raise FixError(f"{target.output}: no compile statement for {obj}")
        path = os.path.realpath(os.path.join(build, index.sources[obj]))
        if path.startswith(build + os.sep):
            generated.append(os.path.relpath(path, build))
            continue
        if not path.startswith(source + os.sep):
            raise FixError(f"{target.output}: {path} is outside the source and build trees")
        relative = os.path.relpath(path, source)
        inside = [m for m in modules if relative.startswith(m.rstrip("/") + "/")]
        repo = _repository(modules[max(inside, key=len)]) if inside else SUPERPROJECT
        repos.setdefault(repo, []).append(relative)
    return repos, generated
