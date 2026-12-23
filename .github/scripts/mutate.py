# Test only: planted errors in the update preview, one at a time; each must make a test fail.
import os, subprocess, sys
def build():
    return subprocess.run(["cmake", "--build", "build", "--target", "launcher-prefixplan-tests"], capture_output=True, text=True, errors="replace")
def test():
    return subprocess.run(["timeout", "600", "build/launcher-prefixplan-tests", "-nocrashhandler"], capture_output=True, text=True, errors="replace",
                          env=dict(os.environ, QT_QPA_PLATFORM="offscreen"))
P, C = "src/prefixplan.cpp", "src/prefixcli.cpp"
MUTATIONS = [
    ("mode ignored in same()", P, "if (e.mode != s.mode) return false;", ""),
    ("unhashed equals unhashed", P, "fileOrLink(e) && !content.isEmpty() && content", "fileOrLink(e) && content"),
    ("import checked after same-as-new", P, "if (fileOrLink(e) && inNew && same(e, *now)) return Rule::SameAsNew;\n", ""),
    ("opaque ignored", P, "if (!opaque.isEmpty()) return Rule::Opaque;", ""),
    ("stale moved without marker proof", P, "item.move = markersReadable || !e.path.contains('/');", "item.move = true;"),
    ("tree moved without marker proof", P, "item.move = markersReadable;\n", "item.move = true;\n"),
    ("tree with import moved", P, "movable = movable && e.marker(\"opaque\") != Manifest::Marker::Set && !below(e.path, imports.apps)", "movable = movable && e.marker(\"opaque\") != Manifest::Marker::Set"),
    ("changed file not blocking", P, "|| item.rule == Rule::ChangedSystemFile;", ";"),
    ("lock not taken", P, "if (::flock(lock.fd, LOCK_SH | LOCK_NB) != 0) return", "if (false) return"),
    ("no running check before the scan", P, "request.atScan(false);\n    if (const QString now = inUse(request, prefix); !now.isEmpty()) return fail(error, now);", "request.atScan(false);"),
    ("no running check after the scan", P, "meanwhile.\n    if (const QString now = inUse(request, prefix); !now.isEmpty()) return fail(error, now);", "meanwhile."),
    ("record digest not compared", P, "if (!recorded.isEmpty() && !receipt.isEmpty() && recorded != receipt)", "if (false)"),
    ("runtime tree not checked", P, "if (installed) {\n        const QString difference", "if (false) {\n        const QString difference"),
    ("owner not checked", P, "if (e.uid != request.uid) refused", "if (false) refused"),
    ("overlay feature ignored", P, "e.overlay.contains(\"redirect\") || e.overlay.contains(\"metacopy\")", "e.overlay.contains(\"redirect\")"),
    ("damaged catalog accepted", P, "if (exists && !apps.isArray()) return", "if (false) return"),
    ("framework not copied whole", P, "(match.hasMatch() ? relative.left(match.capturedEnd()) : relative)", "relative"),
    ("other --from accepted", P, "if (!recorded.isEmpty() && !request.from.isEmpty() && request.from != recorded)", "if (false)"),
    ("journal not checked", P, "if (!journal.isEmpty()) return", "if (false) return"),
    ("copy mode accepted", P, "trimmed() != \"overlayfs\")", "trimmed() == \"none\")"),
    ("dry run makes the lock", P, "if (lockFile.exists() || lockFile.isSymLink()) {", "{ SafeFs::Fd made(SafeFs::lockFileShared(prefix, \".darling-launcher/lock\", 0755, nullptr)); }\n    if (lockFile.exists() || lockFile.isSymLink()) {"),
    ("dry run calls darling", P, "plan->to = request.to;", "plan->to = request.to;\n    ::system(QFile::encodeName(NightlyRuntime::launcherPath(LauncherDiscovery::dataRoot() + \"/runtimes/\" + request.to)).constData());"),
    ("names printed raw", C, "return QString::fromLatin1(path.toPercentEncoding(\"/ ()+,=@\"));", "return QString::fromUtf8(path);"),
    ("errors printed raw", C, "AppNeeds::printable(error, 2000)", "error"),
    ("chain libraries not read", P, "            addLibrary(library);\n", ""),
    ("chain that is no list accepted", P, "if (!chain.isUndefined() && !chain.isArray()) return", "if (false) return"),
    ("damaged chain step accepted", P, "if (!library.startsWith('/') || !LauncherCore::confinedRelative(library.mid(1)))", "if (false)"),
    ("never_setuid counts with --from", P, "!recorded.isEmpty() && QFileInfo::exists(LauncherDiscovery::dataRoot() + \"/runtimes/\" + recorded)\n                            && ", ""),
    ("removed nightly vouches", P, "&& QFileInfo::exists(LauncherDiscovery::dataRoot() + \"/runtimes/\" + recorded)", ""),
    ("counts by item", P, "result.counts[int(item.rule)] += item.entries;", "++result.counts[int(item.rule)];"),
    ("held by item", P, "result.held += item.entries;", "++result.held;"),
    ("blocking by item", C, "blocking = entries(result.blocking);", "blocking = result.blocking.size();"),
    ("manifests not compared again", P, "if (manifestStamp(plan->from) != fromStamp || manifestStamp(plan->to) != toStamp)", "if (false)"),
    ("old manifest not compared again", P, "manifestStamp(plan->from) != fromStamp || ", ""),
    ("new manifest not compared again", P, " || manifestStamp(plan->to) != toStamp", ""),
    ("same nightly accepted", P, "if (plan->from == plan->to) return", "if (false) return"),
    ("record not shown", P, "plan->record = launcher.isEmpty() ? \"a damaged record\" : launcher;", "(void)0;"),
]
bad = 0
r = build(); assert r.returncode == 0, r.stdout[-3000:]
r = test(); assert r.returncode == 0, r.stdout[-3000:]
print("unchanged:", [l for l in r.stdout.splitlines() if l.startswith("Totals")], flush=True)
for name, path, a, b in MUTATIONS:
    text = open(path).read()
    assert text.count(a) == 1, (name, text.count(a))
    open(path, "w").write(text.replace(a, b))
    r = build()
    if r.returncode:
        print(f"{name}: DID NOT BUILD {r.stdout[-600:]}", flush=True); bad += 1
    else:
        r = test()
        failed = [l for l in r.stdout.splitlines() if l.startswith(("FAIL", "Totals"))]
        print(f"{name}: {'KILLED' if r.returncode else 'SURVIVED'} rc {r.returncode} {failed[:2] + failed[-1:]}", flush=True)
        bad += r.returncode == 0
    open(path, "w").write(text)
print(len(MUTATIONS), "planted,", bad, "not caught")
sys.exit(bool(bad))
