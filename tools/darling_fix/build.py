# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuild one component and stage it as an override."""
import json
import os
import shutil

from . import FixError, depfile, link, macho, mapping, nightly, plan, policy, run, sandbox as contract, stage, verify

# what a library loads when some of it is written in Swift
_SWIFT_RUNTIME = "/usr/lib/swift/libswiftCore.dylib"


def _output_directory(out, inputs):
    out = os.path.realpath(out)
    for path in map(os.path.realpath, inputs):
        if os.path.commonpath([out, path]) in (out, path):
            raise FixError(f"the output directory {out} overlaps the input {path}")
    if os.path.exists(out) and os.listdir(out):
        raise FixError(f"the output directory {out} is not empty")
    for name in ("obj", "link", "tmp"):
        os.makedirs(os.path.join(out, "work", name))
    return out


def _record(out, result):
    with open(os.path.join(out, "result.json"), "x") as stream:
        json.dump(result, stream, indent=2)
    return result


def build(nightly_dir, source, build_dir, image, out, sandbox=(), unedited_source=False, ninja="ninja",
          adhoc_sign=None, timeout=600, overlays=None, changed=()):
    """The result record. Its status is "unverified" until a run confirms that the override loads.

    sandbox is contract.bubblewrap, or the caller's own argv prefix, for every step that handles agent-edited
    input. Either is probed before use (contract.check): its own PID and network namespace, nothing visible
    but /usr, the inputs and out, nothing writable but <out>/work, and no process surviving a step.

    changed lists the files a patch touches, relative to source, and overlays gives the patched content of
    each one, {path: host file}. The build is refused unless every one of them is read by a compile or by the
    link, so a file that was added, deleted, renamed or is no part of this library is never passed over."""
    overlays = overlays or {}
    if set(overlays) != set(changed):
        raise FixError("refused: every changed file needs its patched content and nothing else may be overlaid "
                       "(added, deleted and renamed files cannot be built)")
    if not sandbox and (overlays or not unedited_source):
        raise FixError("refused: the source is agent-edited, so a sandbox command is required "
                       "(or state that the source is unedited)")
    # the sandbox binds real paths, so every path we put in a command has to be one
    nightly_dir = os.path.realpath(nightly_dir)
    canonical = policy.check(nightly_dir, image)
    if any(_SWIFT_RUNTIME in slice_.loads for slice_ in macho.read(nightly.root(nightly_dir) + canonical)):
        raise FixError(f"{canonical}: it contains Swift code, which cannot be rebuilt yet")
    source, build_dir = os.path.realpath(source), os.path.realpath(build_dir)
    if plan.within(build_dir, "/", [source]):
        raise FixError("refused: the build tree is inside the source tree, which can be edited")
    index = mapping.Index(build_dir)
    target = index.find(canonical)
    repos, generated = mapping.owners(index, target, source, build_dir)
    adhoc_sign = os.path.realpath(adhoc_sign or os.path.join(build_dir, "src/buildtools/adhoc-sign"))
    overlays = contract.overlaid([source], os.path.join(os.path.realpath(out), "work"),
                                  {os.path.join(source, path): host for path, host in overlays.items()})
    out = _output_directory(out, (nightly_dir, source, build_dir))
    for tool in (ninja, adhoc_sign):
        if "/" in tool and plan.within(tool, build_dir, [source, out]):
            raise FixError(f"refused: the tool {tool} is in a directory that can be edited")
    work = os.path.join(out, "work")
    scratch = os.path.join(work, "tmp")
    read_only = [nightly_dir, source, build_dir, out]
    if callable(sandbox):
        sandbox = sandbox(read_only, work, overlays) if overlays else sandbox(read_only, work)
    if sandbox:
        contract.check(sandbox, work, read_only, scratch, overlays=overlays)
    objects = [i for i in target.inputs if i.endswith(".o")]

    listing = run.run([ninja, "-t", "commands", "-s", *objects, target.output], build_dir, scratch, timeout=timeout)
    commands = {}
    for line in listing.splitlines():
        for part in plan.segments(line):
            if "-o" in part[:-1]:
                commands[part[part.index("-o") + 1]] = line
    missing = [o for o in (*objects, target.output) if o not in commands]
    if missing:
        raise FixError(f"ninja gave no command for {', '.join(missing)}")

    new_objects = {o: os.path.join(work, "obj", f"{n:04}-{os.path.basename(o)}") for n, o in enumerate(objects)}
    compiles = [plan.compile_command(commands[o], o, new, source, build_dir, out) for o, new in new_objects.items()]
    linked = os.path.join(work, "link", os.path.basename(canonical))
    linker = link.Linker(nightly_dir, source, build_dir, out, index.outputs, new_objects)
    link_argv, dropped = linker.command(commands[target.output], target.output, linked)
    used = set(linker.reads)
    for argv in compiles:
        run.run(argv, build_dir, scratch, sandbox, timeout)
        if overlays:
            # read at once, before another step can write it
            used |= depfile.read(argv[argv.index("-o") + 1] + ".d", build_dir)
    unused = sorted(os.path.relpath(path, source) for path in set(overlays) - used)
    if unused:
        raise FixError(f"refused: not part of this library's build: {', '.join(unused)}")
    run.run(link_argv, build_dir, scratch, sandbox, timeout)
    # from here on we work on our own copy, which no sandboxed step can change
    built = os.path.join(out, os.path.basename(canonical))
    stage.copy_out(linked, built)

    original = nightly.root(nightly_dir) + canonical
    failures, notes = verify.compare(original, built)
    result = {"image": canonical, "target": target.output, "repositories": repos, "generated_sources": generated,
              "dropped_dylib_file": dropped, "notes": notes}
    if not failures:
        try:
            directory, variable, binary = stage.stage(nightly_dir, canonical, built, out, adhoc_sign, sandbox, timeout)
        except OSError as error:
            raise FixError(f"cannot stage {canonical}: {error}")
        # signing rewrites the file, so what is staged is compared again
        try:
            failures = verify.compare(original, binary)[0]
        except FixError:
            shutil.rmtree(directory)
            raise
        if failures:
            shutil.rmtree(directory)
    if failures:
        _record(out, {"status": "failed", **result, "failures": failures})
        raise FixError("the rebuilt image does not match the nightly's:\n" + "\n".join(failures))
    return _record(out, {"status": "unverified", **result, "binary": binary, "prepend": {variable: directory}})
