# SPDX-License-Identifier: GPL-3.0-or-later
"""Parse the tree's clang commands once into (option, value) items and emit them only from those: what is
checked is what clang receives. compile_command rewrites a compile; link.py rewrites the link."""
import os
import re
import shlex

from . import FixError

_COMPILER = re.compile(r"clang(\+\+)?(-\d+)?")
_OPTIMIZE_OR_DEBUG = re.compile(r"-O([0-4sgz]|fast)?|-g(gdb)?[0-3]?|-gfull|-gline-tables-only")
# options without a value that neither write, load code nor search for libraries
_FLAGS = (
    r"-std=[\w+:]+|-w|-W(?![a-z],)[^,]*(=[\w,+-]*)?|-m(macosx-version-min|cpu|arch|tune)=[\w.+-]+|"
    r"-m(no-)?omit-leaf-frame-pointer|-mdynamic-no-picc?|-ffp-contract=\w+|-fvisibility=\w+|"
    r"-f(no-)?(objc-constant-literals|common|strict-aliasing|blocks|wrapv|objc-arc|builtin|visibility-inlines-hidden|"
    r"stack-check|stack-protector(-all|-strong)?|exceptions|cxx-exceptions|objc-exceptions|rtti|function-sections|"
    r"data-sections|delete-null-pointer-checks|constant-cfstrings|unroll-loops|objc-legacy-dispatch|unsigned-char|"
    r"signed-char|pic|PIC|pie|PIE|unwind-tables|omit-frame-pointer|objc-weak|asm-blocks|ms-extensions|freestanding)|"
    r"-no-cpp-precomp|-pipe|-pthread|-ansi|-pedantic|-nostdinc(\+\+)?|-nostdlib|-keep_private_externs")
_COMPILE_FLAGS = re.compile(_FLAGS + r"|-MD|-MMD|-MP")
LINK_FLAGS = re.compile(_FLAGS + r"|-shared")
# options with a value, which may be the next argument; a link has no way to name a source or a second output
_COMPILE_VALUES = ("-D", "-U", "-I", "-F", "-include", "-imacros", "-isystem", "-isysroot", "-iquote", "-idirafter",
                   "-target", "-arch", "-B", "-x", "-Xclang", "-MT", "-MQ", "-MF", "-o", "-c")
LINK_VALUES = ("-target", "-arch", "-B", "-o", "-exported_symbols_list", "-sub_library", "-D", "-U", "-include", "-L")
_ATTACHED = ("-fuse-ld=", "-include", "-D", "-U", "-I", "-F", "-L")
# accepted on a link command, where they mean nothing, and left out of ours
UNUSED_BY_LINK = ("-D", "-U", "-include", "-L")
_READ_PATHS = ("-I", "-F", "-include", "-imacros", "-isystem", "-isysroot", "-iquote", "-idirafter", "-c")
_TOOLCHAIN = ("/usr/include", "/usr/lib/clang")
# one more directory a few frameworks include from, allowed on its own
_EXTRA_INCLUDES = ("/usr/lib/dbus-1.0/include",)
_LANGUAGES = ("c", "c++", "objective-c", "objective-c++", "assembler-with-cpp")
def segments(line):
    """The commands of one ninja command line, which may only be chained with '&&'."""
    out = [[]]
    try:
        tokens = shlex.split(line)
    except ValueError as error:
        raise FixError(f"refused a command that cannot be split: {error}")
    for token in tokens:
        if token == "&&":
            out.append([])
        elif token in (";", "|", "||", "&", ">", ">>", "<"):
            raise FixError(f"refused a command that needs a shell ({token})")
        else:
            out[-1].append(token)
    return [s for s in out if s and s != [":"]]


def within(path, base, roots):
    real = os.path.realpath(os.path.join(base, path))
    return any(real == r or real.startswith(r + os.sep) for r in map(os.path.realpath, roots))


def _parse(arguments, values, flags):
    """[(option, value, arguments)]: option is None for an input, "-Wl" for linker arguments."""
    items, rest = [], iter(arguments)
    for token in rest:
        if token == "-Xarch_arm64":
            items.append(_wrapped(token, next(rest, ""), values, flags))
            continue
        # bare forms that swallow what follows
        if token in ("-Wl", "-Wp", "-Wa"):
            raise FixError(f"refused option {token}")
        attached = next((p for p in _ATTACHED if p in (*values, "-fuse-ld=") and token.startswith(p) and token != p),
                        None)
        if token in values:
            option, value, used = token, next(rest, ""), [token]
            used.append(value)
        elif attached:
            option, value, used = attached, token[len(attached):], [token]
        elif not token.startswith(("-", "@")):
            option, value, used = None, token, [token]
        elif token.startswith("-Wl,") and flags is LINK_FLAGS:
            items.append(("-Wl", token[4:].split(","), [token]))
            continue
        elif _OPTIMIZE_OR_DEBUG.fullmatch(token) or flags.fullmatch(token):
            items.append((token, None, [token]))
            continue
        else:
            raise FixError(f"refused option {token}: it is not known to be safe")
        # a response file, or an option that the value would turn into
        # ("=path" means relative to the sysroot)
        if not value or value.startswith(("@", "=")) or (value.startswith("-") and option != "-Xclang"):
            raise FixError(f"refused {token}: {value!r} cannot be its value")
        items.append((option, value, used))
    return items


def _wrapped(prefix, token, values, flags):
    """The item of "-Xarch_arm64 token": one complete argument under the same rules, not an optimization."""
    if _OPTIMIZE_OR_DEBUG.fullmatch(token):
        raise FixError(f"refused {prefix} {token}: only our own optimization options pass")
    items = _parse([token], values, flags)
    if len(items) != 1 or items[0][0] is None:
        raise FixError(f"refused {prefix} {token}")
    option, value, arguments = items[0]
    return option, value, [prefix, *arguments]


def clang(argv, flags, values, build, forbidden):
    """(compiler, items) of a clang command, without the tree's optimization and debug options."""
    if argv and os.path.basename(argv[0]) == "ccache":
        argv = argv[1:]
    if not argv or not _COMPILER.fullmatch(os.path.basename(argv[0])):
        raise FixError(f"refused a step that is not a clang command: {argv[:1]}")
    if "/" in argv[0] and within(argv[0], build, forbidden):
        raise FixError(f"refused: the compiler {argv[0]} is in a directory that can be edited")
    items = [i for i in _parse(argv[1:], values, flags) if not (i[1] is None and _OPTIMIZE_OR_DEBUG.fullmatch(i[0]))]
    for option, value, _ in items:
        # -B and -fuse-ld choose the programs clang runs
        if option in ("-B", "-fuse-ld=") and not within(value, build, [build]):
            raise FixError(f"refused {option} {value}: it is outside the build tree")
        if option == "-x" and value not in _LANGUAGES or option == "-Xclang" and value != "-fptrauth-calls":
            raise FixError(f"refused option {option} {value}")
    return argv[0], items


def emit(compiler, items):
    argv = [compiler, *(a for item in items for a in item[2]), "-O2", "-g"]
    if any("-O0" in a for a in argv):
        raise FixError("refused: -O0 remains in the command")
    return argv


def compile_command(line, obj, new_object, source, build, out):
    """The argv that builds the tree's object obj as new_object."""
    parts = segments(line)
    if len(parts) != 1:
        raise FixError(f"refused a chained compile command for {obj}")
    compiler, items = clang(parts[0], _COMPILE_FLAGS, _COMPILE_VALUES, build, [source, build, out])
    found = {name: [v for o, v, _ in items if o == name] for name in ("-o", "-c", "-MF")}
    if found["-o"] != [obj] or len(found["-c"]) != 1 or len(found["-MF"]) > 1 or any(i[0] is None for i in items):
        raise FixError(f"the command does not compile exactly {obj}")
    for option, value, _ in items:
        if (option in _READ_PATHS and os.path.realpath(os.path.join(build, value)) not in _EXTRA_INCLUDES
                and not within(value, build, [source, build, out, *_TOOLCHAIN])):
            raise FixError(f"refused {option} {value}: it reads outside the source, build and toolchain")
    ours = {"-o": new_object, "-MF": new_object + ".d"}
    # the dependency file is how a build proves which files it read; -MMD would leave -isystem headers out
    argv = emit(compiler, [(o, v, [o, ours[o]] if o in ours else a) for o, v, a in items if o != "-MMD"])
    options = [o for o, _, _ in items]
    return argv + (["-MD"] if "-MD" not in options else []) + ([] if found["-MF"] else ["-MF", ours["-MF"]])
