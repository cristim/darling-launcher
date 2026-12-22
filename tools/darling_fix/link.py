# SPDX-License-Identifier: GPL-3.0-or-later
"""Rewrite the tree's link command so that the output is ours and every library the nightly's."""
import os
import posixpath

from . import FixError, macho, nightly, plan

# linker options and the number of values each takes
_LINKER = {
    **dict.fromkeys(("-Z", "-flat_namespace", "-bind_at_load", "-pie", "-dead_strip", "-no_arch_warnings",
                     "-keep_private_externs", "-data_const", "-fixup_chains", "-not_for_dyld_shared_cache",
                     "-no_implicit_dylibs", "-bundle"), 0),
    **dict.fromkeys(("-compatibility_version", "-current_version", "-dylib_install_name", "-install_name",
                     "-undefined", "-multiply_defined", "-sdk_version", "-image_base", "-init", "-e",
                     "-sub_library"), 1),
    "-alias": 2, "-segprot": 3, "-sectalign": 3, "-rename_section": 4}
_LIBRARY = ("-reexport_library", "-upward_library", "-weak_library", "-needed_library")
_READS = ("-exported_symbols_list", "-unexported_symbols_list", "-reexported_symbols_list", "-order_file",
          "-alias_list", "-force_symbols_not_weak_list", "-force_symbols_weak_list", "-interposable_list")


class Linker:
    def __init__(self, nightly_dir, source, build, out, outputs, objects):
        """outputs is {link output: install name}; objects is {tree object: rebuilt object}."""
        self.nightly, self.source, self.build = nightly_dir, source, os.path.realpath(build)
        self.out, self.outputs = out, {self._real(o): name for o, name in outputs.items()}
        self.objects = objects
        self.reads = set()  # the source and build files the linker is told to read

    def _real(self, path):
        return os.path.realpath(os.path.join(self.build, path))

    def _host(self, name):
        path = nightly.host(self.nightly, name)
        if path is None:
            raise FixError(f"the nightly has no {name}")
        return path

    def command(self, line, output, new_output):
        parts = plan.segments(line)
        for step in parts[1:]:
            if not (step[0] == "cd" or os.path.basename(step[0]) == "adhoc-sign"):
                raise FixError(f"refused: the target has a post-link step this tool does not replay: {step[0]}")
        compiler, items = plan.clang(parts[0], plan.LINK_FLAGS, plan.LINK_VALUES, self.build,
                                 [self.source, self.build, self.out])
        if [v for o, v, _ in items if o == "-o"] != [output]:
            raise FixError(f"the command does not link {output}")
        known = dict(self.outputs)
        for option, pieces, _ in items:
            if option == "-Wl" and pieces[0] == "-dylib_file" and len(pieces) == 2:
                name, _, path = pieces[1].partition(":")
                if not name.startswith("@"):
                    known[self._real(path)] = name
        used, dropped, out = {}, [], []
        flag, wanted = "", 0

        def library(path):
            name = known.get(self._real(path))
            if name is None:
                raise FixError(f"refused link input {path}: it is neither a rebuilt object nor a nightly library")
            used[name] = self._host(name)
            return used[name]

        def readable(path):
            if not plan.within(path, self.build, [self.build, self.source]):
                raise FixError(f"refused: the linker would read {path}, outside the source and build trees")
            self.reads.add(self._real(path))
            return path

        def dylib_file(value):
            name, colon, path = value.partition(":")
            if not colon:
                raise FixError(f"refused a malformed -dylib_file: {value}")
            found = name if nightly.host(self.nightly, name) else known.get(self._real(path))
            if found is None or not nightly.host(self.nightly, found):
                dropped.append(name)
                return None
            used[name] = self._host(found)
            return f"{name}:{used[name]}"

        for option, value, arguments in items:
            # what we take for linker arguments must be exactly what ld receives, or a value slot hides an input
            if wanted and option != "-Wl":
                raise FixError(f"refused: {arguments[0]} comes between {flag} and its value")
            if option == "-Wl":
                wrapper, pieces = arguments[:-1], []
                # clang drops an -Xarch_ argument for another target, so it must not take or leave a value
                if wanted and wrapper:
                    raise FixError(f"refused: {wrapper[0]} {arguments[-1]} leaves {flag} without its value")
                for piece in value:
                    # ld reads further arguments from @files
                    if piece.startswith("@") and not piece.startswith(("@rpath", "@loader_path", "@executable_path")):
                        raise FixError(f"refused linker argument {piece}")
                    if wanted:
                        wanted -= 1
                        if flag == "-rpath-link":
                            continue
                        if flag in _LIBRARY:
                            piece = library(piece)
                        elif flag in _READS or (flag == "-sectcreate" and not wanted):
                            readable(piece)
                        elif flag == "-dylib_file":
                            if not pieces:
                                raise FixError("refused: -dylib_file and its value are in different arguments")
                            piece = dylib_file(piece)
                            if piece is None:
                                pieces.pop()
                                continue
                    elif piece in _LINKER:
                        flag, wanted = piece, _LINKER[piece]
                    elif piece in _LIBRARY or piece in _READS or piece in ("-dylib_file", "-rpath-link"):
                        flag, wanted = piece, 1
                        if piece == "-rpath-link":
                            continue
                    elif piece == "-sectcreate":
                        flag, wanted = piece, 3
                    else:
                        raise FixError(f"refused linker option {piece}: it is not known to be safe")
                    pieces.append(piece)
                if wanted and wrapper:
                    raise FixError(f"refused: {wrapper[0]} {arguments[-1]} leaves {flag} without its value")
                arguments = [*wrapper, ",".join(["-Wl", *pieces])] if pieces else []
            elif option is None:
                arguments = [self.objects[value] if value in self.objects else library(value)]
            elif option == "-o":
                arguments = ["-o", new_output]
            elif option == "-exported_symbols_list":
                readable(value)
            elif option in plan.UNUSED_BY_LINK:
                continue
            out.append((option, value, arguments))
        if wanted:
            raise FixError(f"refused: {flag} has no value")
        argv = plan.emit(compiler, out)
        argv += [f"-Wl,-dylib_file,{n}:{p}" for n, p in self._reexports(used).items()]
        return argv, dropped

    def _reexports(self, used):
        """-dylib_file entries for everything the used libraries re-export, transitively."""
        extra, queue = {}, list(used.items())
        while queue:
            name, path = queue.pop()
            for image in macho.read(path):
                for child in image.reexports:
                    if child in used or child in extra:
                        continue
                    guest = child
                    if child.startswith("@loader_path/"):
                        guest = posixpath.join(posixpath.dirname(path[len(nightly.root(self.nightly)):]), child[13:])
                    found = nightly.host(self.nightly, guest)
                    if found is None:
                        raise FixError(f"the nightly has no {child}, which {name} re-exports")
                    extra[child] = found
                    queue.append((child, found))
        return extra
