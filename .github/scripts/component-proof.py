"""proof.py <out> <name> <image> <data folder> <nightly id>: one library through darling-verify-build.py."""
import json, os, re, subprocess, sys, time

out, name, image, data, nightly_id = sys.argv[1:]
sys.path.append(os.path.join(out, "tools"))
from darling_fix import FixError, macho, mapping, nightly  # noqa: E402

runtime = os.path.join(data, "runtimes", nightly_id)
tree = os.path.realpath(os.path.join(data, "component-trees", nightly_id))
source, build = os.path.join(tree, "source"), os.path.join(tree, "build")


def git(git_dir, *args, data=None):
    env = dict(os.environ, GIT_DIR=git_dir, GIT_INDEX_FILE=os.path.join(git_dir, "proof-index"),
               GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null")
    return subprocess.run(["git", *args], input=data, env=env, check=True, capture_output=True).stdout


def prepare():
    """(repository, base, clone, patch, tree id): a clone that holds only the pinned commit."""
    index = mapping.Index(build)
    repos, _ = mapping.owners(index, index.find(image), source, build)
    with open(os.path.join(tree, "component-tree.json"), encoding="utf-8") as stream:
        pinned = json.load(stream)["repos"]
    for repository, files in repos.items():
        if repository not in pinned:
            continue
        module = os.path.relpath(os.path.join(tree, pinned[repository]["path"]), source)
        prefix = "" if module == "." else module + "/"
        usable = sorted(f for f in files if f.startswith(prefix) and f.endswith((".m", ".c"))
                        and not os.path.islink(os.path.join(source, f)))
        if usable:
            break
    else:
        raise SystemExit(f"{name}: no source file of a pinned repository is compiled into it")
    base, changed = pinned[repository]["sha"], usable[0]
    clone = os.path.join(out, f"{name}-clone")
    subprocess.run(["git", "init", "-q", "--template=", clone], check=True)
    git_dir = os.path.join(clone, ".git")
    git(git_dir, "fetch", "-q", "--depth", "1", f"https://github.com/{repository}.git", base)
    git(git_dir, "cat-file", "-e", base + "^{commit}")
    inside = os.path.relpath(changed, module)
    mode = git(git_dir, "ls-tree", base, "--", inside).split()[0].decode()
    with open(os.path.join(source, changed), "rb") as stream:
        content = stream.read() + b"\n// proof: a comment only\n"
    blob = git(git_dir, "hash-object", "-w", "--stdin", data=content).decode().strip()
    git(git_dir, "read-tree", base)
    git(git_dir, "update-index", "--cacheinfo", f"{mode},{blob},{inside}")
    expected = git(git_dir, "write-tree").decode().strip()
    patch = os.path.join(out, f"{name}.patch")
    with open(patch, "wb") as stream:
        stream.write(git(git_dir, "diff-tree", "-p", "--binary", base, expected))
    print(f"{name}: {repository} at {base}, comment appended to {inside}")
    return repository, base, clone, patch, expected


def compare(built):
    new = macho.read(built)[0]
    original = nightly.host(runtime, image)
    old = next(s for s in macho.read(original) if s.cputype == new.cputype)
    print(f"{name}: compared load commands, nightly's slice against the rebuilt file")
    for field in ("install_name", "compat_version", "cpusubtype", "filetype"):
        print(f"  {field}: {getattr(old, field)} | {getattr(new, field)}")
    for field in ("loads", "reexports", "rpaths", "exports"):
        before, after = set(getattr(old, field)), set(getattr(new, field))
        print(f"  {field}: {len(before)} | {len(after)}, lost {sorted(before - after)}, new {sorted(after - before)}")
    print(f"{name}: re-exports of the rebuilt file:")
    for library in new.reexports:
        print(f"  {library}")


def versions(path, cputype, command="LC_REEXPORT_DYLIB"):
    """{library: (current, compatibility version)} of the load commands of that kind in one slice."""
    arch = {0x0100000C: "arm64", 0x01000007: "x86_64"}[cputype]
    text = subprocess.run(["llvm-objdump", "--macho", "--private-headers", f"--arch={arch}", path], check=True,
                          capture_output=True, text=True).stdout
    found = {}
    for block in re.split(r"(?m)^Load command \d+$", text):
        if re.search(rf"cmd {command}\b", block):
            library = re.search(r"name (.+) \(offset \d+\)", block)[1]
            current = re.search(r"current version (\S+)", block)[1]
            found[library] = (current, re.search(r"compatibility version (\S+)", block)[1])
    return found


def same_overlays(built):
    """Names do not prove that the real libraries were linked: a placeholder has other versions."""
    cputype = macho.read(built)[0].cputype
    old, new = versions(nightly.host(runtime, image), cputype), versions(built, cputype)
    same = set(old) == set(new)
    print(f"{name}: re-export versions (current, compatibility), rebuilt | installed library's own (LC_ID_DYLIB)")
    print("  (the values of the nightly's original are information only: it was linked against the placeholder)")
    for library in sorted(set(old) | set(new)):
        path = nightly.host(runtime, library)
        real = next(iter(versions(path, cputype, "LC_ID_DYLIB").values())) if path else None
        ok = real is not None and new.get(library) == real
        same = same and ok
        print(f"  {library}: {new.get(library)} | {real}{'' if ok else '  DIFFERS'}; original {old.get(library)}")
    return same


def main():
    repository, base, clone, patch, expected = prepare()
    result_dir = os.path.join(out, name)
    argv = [sys.executable, "-I", os.path.join(out, "tools", "darling-verify-build.py"), "--nightly", runtime,
            "--source", source, "--build", build, "--clone", clone, "--repository", repository, "--base", base,
            "--patch", patch, "--tree", expected, "--image", image, "--out", result_dir]
    print(f"{name}: {' '.join(argv)}", flush=True)
    started = time.monotonic()
    status = subprocess.run(argv).returncode
    seconds = time.monotonic() - started
    accepted, overlays = status == 0, False
    print(f"{name}: result {'accepted' if accepted else 'REFUSED OR FAILED'} (status {status}), "
          f"{seconds:.0f} s for both arms")
    for arm in ("control", "patched"):
        built = os.path.join(result_dir, arm, os.path.basename(image))
        if os.path.isfile(built):
            print(f"{name}: {arm} file {built}, {os.path.getsize(built)} bytes")
            if arm == "control":
                compare(built)
                overlays = same_overlays(built)
        else:
            print(f"{name}: the {arm} arm linked no file")
    print(f"{name}: output folder", subprocess.run(["du", "-sh", result_dir], capture_output=True, text=True).stdout.strip())
    if not overlays:
        print(f"{name}: FAILED: the re-exports are not the installed libraries, or there is no file to compare")
        return status or 1
    return status


if __name__ == "__main__":
    sys.exit(main())
