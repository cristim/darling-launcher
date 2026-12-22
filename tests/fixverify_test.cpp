// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "fixverify.h"
#include "nightly_fixture.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>
#include <memory>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
const QString kLock = ".darling-launcher/lock";

// A guest whose library is a file holding the names it exports; the app needs _b. $DPREFIX.t steers a run:
// hook.<n> is sourced in the n-th start of the app.
const QByteArray kGuest = R"SH(T="$DPREFIX.t"
up() { echo 4242 > "$DPREFIX/.init.pid"; mkdir -p "$T/proc/4242"; }
hang() { echo $$ > "$T/app.pid"; echo $$ >> "$T/pids"; exec /bin/sleep 30; }
case "$1" in
shutdown) [ -e "$T/noshutdown" ] && exit 1
  rm -f "$DPREFIX/.init.pid"; rm -rf "$T/proc/4242"
  [ -f "$T/app.pid" ] && kill "$(cat "$T/app.pid")" && rm "$T/app.pid"
  exit 0;;
shell) up; [ -f "$T/hook.shell" ] && . "$T/hook.shell"; exit 0;;
exec) up
  n=$(($(cat "$T/n" 2>/dev/null || echo 0)+1)); echo $n > "$T/n"
  env > "$T/env.$n"
  lib=/usr/lib/libx.dylib; have=_a
  if [ -n "$DYLD_LIBRARY_PATH" ]; then lib="$DYLD_LIBRARY_PATH/libx.dylib"; have=$(cat "${lib#/Volumes/SystemRoot}"); fi
  [ -f "$T/hook.$n" ] && . "$T/hook.$n"
  echo "dyld: loaded: $lib"
  case $have in *_b*) exit 0;; esac
  printf 'dyld: Symbol not found: _b\n  Referenced from: /Applications/X.app/Contents/MacOS/X\n  Expected in: %s\n' "$lib"
  exit 134;;
esac)SH";

// Stands in for darling-verify-build.py: the control library exports _a, the patched one what the patch says.
const QByteArray kBuildTool = R"PY(import json, os, subprocess, sys, time
args = dict(zip(sys.argv[1::2], sys.argv[2::2]))
here = os.path.dirname(os.path.realpath(__file__))
with open(here + "/build.args", "w") as stream:
    json.dump(args, stream)
if os.path.exists(here + "/build.fail"):
    sys.exit("darling-verify-build: refused: because")
result = {}
for arm, text in (("control", "_a"), ("patched", open(args["--patch"]).read())):
    directory = f"{args['--out']}/{arm}/override"
    os.makedirs(directory)
    with open(directory + "/libx.dylib", "w") as stream:
        stream.write(text)
    result[arm] = {"binary": directory + "/libx.dylib", "prepend": {"DYLD_LIBRARY_PATH": directory}}
if os.path.exists(here + "/build.hang"):
    # A step in a session of its own, which only the tool's own cleanup ends.
    step = subprocess.Popen(["/bin/sleep", "30"], start_new_session=True)
    try:
        with open(here + "/pids", "w") as stream:
            stream.write(f"{os.getpid()}\n{step.pid}\n")
        time.sleep(30)
    finally:
        step.kill()
        step.wait()
if os.path.exists(here + "/build.elsewhere"):
    elsewhere = here + "/elsewhere"
    os.makedirs(elsewhere)
    os.rename(result["patched"]["binary"], elsewhere + "/libx.dylib")
    result["patched"] = {"binary": elsewhere + "/libx.dylib", "prepend": {"DYLD_LIBRARY_PATH": elsewhere}}
print(json.dumps(result))
)PY";

QByteArray slurp(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
QMap<QString, QByteArray> snapshot(const QString &root) {
    QMap<QString, QByteArray> files;
    for (QDirIterator it(root, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories); it.hasNext();) {
        const QString path = it.next();
        if (!path.endsWith(kLock) && !path.endsWith("/.darling-launcher")) files.insert(path, slurp(path));
    }
    return files;
}
bool alive(const QByteArray &pids) {
    for (const QByteArray &pid : pids.split('\n'))
        if (pid.toInt() > 0 && ::kill(pid.toInt(), 0) == 0) return true;
    return false;
}
bool lockable(const QString &prefix) {
    QString error;
    return SafeFs::Fd(SafeFs::lockFile(prefix, kLock, 0755, &error)).fd >= 0;
}
}

class FixVerifyTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> dir;
    QString t, data, launcher;
    FixVerify::Options options;
    FixVerify::Hooks hooks;
    int asked = 0;

    QByteArray calls() const {
        QByteArrayList words;
        for (const QByteArray &line : slurp(options.prefix + ".calls").split('\n'))
            if (!line.isEmpty()) words << line.split(' ').first();
        return words.join(' ');
    }
    QStringList folders() const { return QDir(data + "/verify").entryList(QDir::Dirs | QDir::NoDotAndDotDot); }
    QString folder() const { return data + "/verify/" + folders().value(0); }
    QJsonObject record() const { return QJsonDocument::fromJson(slurp(folder() + "/record.json")).object(); }
    void hook(const QString &run, const QByteArray &script) { QVERIFY(writeFile(t + "/hook." + run, script)); }
    void serverGone() { QFile::remove(options.prefix + "/.init.pid"); QDir(t + "/proc/4242").removeRecursively(); }
    // Nothing left of one verification: no built library, no process, both locks free.
    void clean() {
        for (const QString &name : folders()) QCOMPARE(QDir(data + "/verify/" + name).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{"record.json"});
        QTRY_VERIFY(!alive(slurp(t + "/pids") + slurp(t + "/tool/pids")));
        QVERIFY(lockable(options.prefix));
    }

private slots:
    void init() {
        dir = std::make_unique<QTemporaryDir>();
        const QString root = QFileInfo(dir->path()).canonicalFilePath();
        qputenv("HOME", root.toUtf8());
        data = root + "/.darling-launcher";
        launcher = makeNightly(fakeDarling(kGuest));
        options = {};
        options.prefix = root + "/prefix"; t = options.prefix + ".t";
        QVERIFY(QDir().mkpath(options.prefix + "/private/etc") && QDir().mkpath(t + "/proc") && QDir().mkpath(root + "/source") && QDir().mkpath(root + "/build"));
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(launcher, options.prefix, &error), qPrintable(error));
        PrefixState::systemProcFs().procRoot = t + "/proc";
        options.launcher = launcher;
        options.app = "/Applications/X.app/Contents/MacOS/X";
        options.failure = {"_b", options.app, "/usr/lib/libx.dylib", false};
        options.source = root + "/source"; options.build = root + "/build"; options.clone = root + "/clone";
        options.repository = "darlinghq/darling-x"; options.base = "base"; options.tree = "tree"; options.patch = root + "/patch";
        QVERIFY(writeFile(options.patch, "_a _b"));
        options.buildTool = t + "/tool/build.py";
        QVERIFY(writeFile(options.buildTool, kBuildTool));
        options.failureLimitMs = options.warmUpMs = 20000; options.minWorkMs = 500; options.maxWorkMs = 5000;
        options.stoppedMs = 1000; options.minFreeBytes = 1 << 20;
        asked = 0;
        hooks = {};
        hooks.consent = [this] { ++asked; return true; };
        hooks.cancelled = [this] { return QFileInfo::exists(t + "/cancel"); };
    }

    void verifiedWithNothingInstalled() {
        const auto prefixBefore = snapshot(options.prefix), runtimeBefore = snapshot(data + "/runtimes");
        qputenv("DYLD_INSERT_LIBRARIES", "/evil"); qputenv("GH_TOKEN", "secret");
        const auto unset = qScopeGuard([] { qunsetenv("DYLD_INSERT_LIBRARIES"); qunsetenv("GH_TOKEN"); });
        QStringList progress;
        hooks.progress = [&](const QString &message) { progress << message; };
        bool startsRefused = false;
        hook("shell", "env >> \"$T/env.shell\"");
        hooks.consent = [&] {
            ++asked;
            QString error;
            startsRefused = SafeFs::Fd(SafeFs::lockFileShared(options.prefix, kLock, 0755, &error)).fd < 0 && calls().count("exec") == 1;
            return true;
        };
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(result.verified && !result.cancelled && result.reason.isEmpty(), qPrintable(result.reason));
        QVERIFY(startsRefused);
        QCOMPARE(asked, 1);
        QVERIFY(progress.size() >= 9);
        QCOMPARE(result.runs.size(), 7);
        QCOMPARE(calls(), QByteArray("status shell exec shutdown") + QByteArray(" status shell exec shutdown").repeated(6));
        const QStringList lines = QString::fromUtf8(slurp(options.prefix + ".calls")).split('\n', Qt::SkipEmptyParts);
        for (const QString &line : lines) QVERIFY2(line.endsWith("rootless=1 nonroot=unset"), qPrintable(line));
        // The guest system boots without the library; only the app gets it.
        const QByteArray boots = slurp(t + "/env.shell");
        QCOMPARE(boots.count("DPREFIX="), 7);
        QVERIFY2(!boots.contains("DYLD_"), boots.constData());
        for (int n = 1; n <= 7; ++n) {
            const QByteArray env = slurp(t + "/env." + QString::number(n));
            QVERIFY(env.contains("DYLD_PRINT_LIBRARIES=1\n") && env.contains("DARLING_CRASH_REPORT=1\n") && env.contains("DPREFIX=" + options.prefix.toUtf8() + '\n'));
            QVERIFY(!env.contains("DYLD_INSERT") && !env.contains("secret"));
            const QByteArray arm = n == 1 ? "" : n % 2 ? "patched" : "control";
            QCOMPARE(env.contains("DYLD_LIBRARY_PATH="), n > 1);
            if (n > 1) QVERIFY(env.contains("DYLD_LIBRARY_PATH=/Volumes/SystemRoot" + data.toUtf8() + "/verify/") && env.contains("/out/" + arm + "/override\n"));
        }
        const QJsonObject args = QJsonDocument::fromJson(slurp(t + "/tool/build.args")).object();
        QCOMPARE(args["--nightly"].toString(), data + "/runtimes/" + kNightlyId);
        QCOMPARE(args["--image"].toString(), QString("/usr/lib/libx.dylib"));
        for (const auto &[name, value] : {std::pair{"--source", options.source}, {"--build", options.build}, {"--clone", options.clone},
                                          {"--repository", options.repository}, {"--base", options.base}, {"--patch", options.patch}, {"--tree", options.tree}})
            QCOMPARE(args[name].toString(), value);
        QCOMPARE(result.record, folder() + "/record.json");
        QVERIFY(record()["verified"].toBool() && !record()["running"].toBool() && record()["runs"].toArray().size() == 7);
        clean();
        QCOMPARE(snapshot(options.prefix), prefixBefore);
        QCOMPARE(snapshot(data + "/runtimes"), runtimeBefore);
    }
    void verdicts_data() {
        QTest::addColumn<QString>("run"); QTest::addColumn<QByteArray>("script"); QTest::addColumn<QByteArray>("patch");
        QTest::addColumn<QString>("reason"); QTest::addColumn<int>("runs");
        const QByteArray fixes = "_a _b", stays = "echo \"dyld: loaded: $lib\"; hang";
        QTest::newRow("the app works already") << "1" << QByteArray("have=_b") << fixes << "did not happen again" << 1;
        QTest::newRow("the patch does not help") << "" << QByteArray() << QByteArray("_a") << "still does not work" << 7;
        QTest::newRow("one patched run differs") << "5" << QByteArray("have=_a") << fixes << "differ between runs" << 7;
        QTest::newRow("one control run differs") << "4" << QByteArray("have=_b") << fixes << "did not fail the same way" << 7;
        QTest::newRow("the library is not loaded") << "3" << QByteArray("lib=/usr/lib/other.dylib") << fixes << "not reported as loaded" << 7;
        QTest::newRow("too much output") << "3" << QByteArray("head -c 9000 /dev/zero | tr '\\0' x; echo") << fixes << "too much" << 7;
        QTest::newRow("still running at the limit") << "3" << stays << fixes << "" << 7;
        QTest::newRow("a control hangs") << "2" << stays << fixes << "did not fail the same way" << 7;
    }
    void verdicts() {
        QFETCH(QString, run); QFETCH(QByteArray, script); QFETCH(QByteArray, patch); QFETCH(QString, reason); QFETCH(int, runs);
        QVERIFY(writeFile(options.patch, patch));
        if (!run.isEmpty()) hook(run, script);
        options.outputLimit = 4096;
        if (QTest::currentDataTag() == QByteArray("a control hangs")) options.failureLimitMs = 1000;
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QCOMPARE(result.verified, reason.isEmpty());
        QVERIFY2(result.reason.contains(reason), qPrintable(result.reason));
        QCOMPARE(result.runs.size(), runs);
        QCOMPARE(calls().count("shutdown") >= runs, true);
        QCOMPARE(QFileInfo::exists(t + "/tool/build.args"), runs > 1);
        QCOMPARE(record()["verified"].toBool(), result.verified);
        clean();
    }
    // A patched run gets three times as long as the failures took, so one that fails late is not taken for working.
    void aPatchedRunOutlastsTheSlowFailures() {
        for (const char *run : {"2", "4", "6"}) hook(run, "/bin/sleep 0.6");
        hook("3", "echo \"dyld: loaded: $lib\"; /bin/sleep 1; exit 3");
        options.minWorkMs = 100;
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.reason.contains("differ"), qPrintable(result.reason));
    }
    // Output without a pause must not keep the time limit or the size limit from being applied.
    // Not `yes`: it prints gigabytes, which all stay in memory once the runner has a bug here.
    void endlessOutputIsStoppedAtTheLimit() {
        hook("3", "echo \"dyld: loaded: $lib\"; exec timeout 12 sh -c 'while :; do echo x; done'");
        options.maxWorkMs = 1000; options.outputLimit = 4096;
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.reason.contains("too much"), qPrintable(result.reason));
        QVERIFY2(result.runs.value(2).seconds < 11, qPrintable(QString::number(result.runs.value(2).seconds)));
        clean();
    }
    // The app prints 200 MB while a slow `darling shutdown` is waited for.
    void outputDuringTheShutdownIsDropped() {
        makeNightly(fakeDarling("[ \"$1\" = shutdown ] && [ \"$(cat \"$DPREFIX.t/n\")\" = 3 ] && touch \"$DPREFIX.t/stopping\" && sleep 2\n" + kGuest));
        hook("3", "until [ -e \"$T/stopping\" ]; do sleep 0.05; done; head -c 200000000 /dev/zero; exec sleep 12");
        options.maxWorkMs = 1000;
        const auto peak = [] { rusage usage; ::getrusage(RUSAGE_SELF, &usage); return usage.ru_maxrss / 1024; };
        const long before = peak();
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.reason.contains("too much"), qPrintable(result.reason));
        QVERIFY2(peak() - before < 100, qPrintable(QString::number(peak() - before) + " MB"));
        clean();
    }
    void aClientThatOutlivesTheShutdownIsKilled() {
        hook("3", "echo \"dyld: loaded: $lib\"; echo $$ >> \"$T/pids\"; /bin/sleep 30 & echo $! >> \"$T/pids\"; wait");
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(result.verified, qPrintable(result.reason));
        clean();
    }
    void refusals_data() {
        QTest::addColumn<QString>("kind"); QTest::addColumn<QString>("reason");
        for (const auto &[kind, reason] : {std::pair{"a start holds the lock", "being started"}, {"a writer holds the lock", "lock"},
                 {"server running", "may be running"}, {"darling starting", "in use"}, {"unfinished update", "did not finish"},
                 {"uninitialized", "not initialized"}, {"not a nightly", "Only a Darling nightly"}, {"damaged nightly", "damaged"},
                 {"prefix needs update", "needs update"}, {"a missing library", "Only a missing symbol"}, {"no consent hook", "consent"},
                 {"no component tree", "component tree"}, {"disk full", "free space"}, {"no app", "executable"}})
            QTest::newRow(kind) << QString(kind) << QString(reason);
    }
    void refusals() {
        QFETCH(QString, kind); QFETCH(QString, reason);
        QString error;
        std::unique_ptr<SafeFs::Fd> held;
        if (kind == "a start holds the lock") held.reset(new SafeFs::Fd(SafeFs::lockFileShared(options.prefix, kLock, 0755, &error)));
        if (kind == "a writer holds the lock") held.reset(new SafeFs::Fd(SafeFs::lockFile(options.prefix, kLock, 0755, &error)));
        if (kind == "server running") QVERIFY(writeFile(options.prefix + "/.init.pid", "77") && writeFile(t + "/proc/77/comm", "darlingserver\n"));
        if (kind == "darling starting") QVERIFY(writeFile(t + "/proc/77/comm", "darling\n") && writeFile(t + "/proc/77/environ", "DPREFIX=" + options.prefix.toUtf8()));
        if (kind == "unfinished update") QVERIFY(writeFile(options.prefix + "/.darling-launcher/updates/1/journal.json", R"({"state":"applying"})"));
        if (kind == "uninitialized") QVERIFY(QDir(options.prefix + "/private").removeRecursively());
        if (kind == "not a nightly") QVERIFY(writeFile(options.launcher = t + "/darling", fakeDarling(kGuest), true));
        if (kind == "damaged nightly") QVERIFY(QFile::remove(data + "/runtimes/" + kNightlyId + "/opt/darling/bin/darlingserver"));
        if (kind == "prefix needs update") QVERIFY(NightlyRuntime::recordRuntime(t + "/darling", options.prefix, &error));
        if (kind == "a missing library") options.failure.missingLibrary = true;
        if (kind == "no consent hook") hooks.consent = nullptr;
        if (kind == "no component tree") options.build += "-gone";
        if (kind == "disk full") options.minFreeBytes = std::numeric_limits<qint64>::max();
        if (kind == "no app") options.app.clear();
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.reason.contains(reason), qPrintable(result.reason));
        QVERIFY(result.record.isEmpty() && folders().isEmpty());
        QCOMPARE(calls(), QByteArray()); // above all no shutdown of someone else's processes
    }
    void aPrefixTakenIntoUseBetweenRunsIsLeftAlone() {
        hooks.consent = [this] { return writeFile(options.prefix + "/.init.pid", "77") && writeFile(t + "/proc/77/comm", "darlingserver\n"); };
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(result.reason.contains("in use"), qPrintable(result.reason));
        QCOMPARE(calls(), QByteArray("status shell exec shutdown status"));
    }
    void declinedConsentRunsNoBuiltLibrary() {
        hooks.consent = [this] { ++asked; return false; };
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && !result.cancelled && result.reason.contains("declined"), qPrintable(result.reason));
        QCOMPARE(asked, 1);
        QCOMPARE(calls(), QByteArray("status shell exec shutdown"));
        QCOMPARE(record()["reason"].toString(), result.reason);
        clean();
    }
    void failures_data() {
        QTest::addColumn<QString>("file"); QTest::addColumn<QByteArray>("script"); QTest::addColumn<QString>("reason");
        QTest::newRow("warm-up fails") << "hook.shell" << QByteArray("echo broken; exit 3") << "cannot be started: broken";
        QTest::newRow("build fails") << "tool/build.fail" << QByteArray() << "refused: because";
        QTest::newRow("build answers nonsense") << "tool/build.elsewhere" << QByteArray() << "did not say where";
    }
    void failures() {
        QFETCH(QString, file); QFETCH(QByteArray, script); QFETCH(QString, reason);
        QVERIFY(writeFile(t + "/" + file, script));
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.reason.contains(reason), qPrintable(result.reason));
        QVERIFY(calls().endsWith("shutdown"));
        QCOMPARE(asked, 0);
        clean();
    }
    // The tool that is part of the launcher is unpacked and reaches its own first check.
    void theEmbeddedBuildToolRuns() {
        options.buildTool.clear();
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(result.reason.contains("darling-verify-build: the base commit 'base' is not a full object id"), qPrintable(result.reason));
        clean();
    }
    void aFailedShutdownCannotBeJudged() {
        QVERIFY(writeFile(t + "/noshutdown", ""));
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY2(!result.verified && result.runs.isEmpty() && result.reason.contains("could not be shut down"), qPrintable(result.reason));
        QVERIFY(record()["running"].toBool()); // so that the next start offers to stop it
        const auto left = FixVerify::sweep();
        QCOMPARE(left.size(), 1);
        QVERIFY(left.first().prefix == options.prefix && left.first().launcher == launcher);
        QCOMPARE(FixVerify::sweep().size(), 1); // still running, so said again
        serverGone();
        QVERIFY(FixVerify::sweep().isEmpty() && !record()["running"].toBool());
    }
    void cancel_data() {
        QTest::addColumn<QString>("phase"); QTest::addColumn<int>("starts");
        for (const auto &[phase, starts] : {std::pair{"shell", 0}, {"1", 1}, {"build", 1}, {"consent", 1}, {"2", 2}, {"3", 3}})
            QTest::newRow(phase) << QString(phase) << starts;
    }
    void cancel() {
        QFETCH(QString, phase); QFETCH(int, starts);
        if (phase == "consent") hooks.consent = [this] { return writeFile(t + "/cancel", ""); };
        else if (phase == "build") {
            QVERIFY(writeFile(t + "/tool/build.hang", ""));
            hooks.cancelled = [this] { return QFileInfo::exists(t + "/tool/pids") && !slurp(t + "/tool/pids").isEmpty(); };
        } else hook(phase, "touch \"$T/cancel\"; hang");
        QElapsedTimer clock; clock.start();
        const FixVerify::Result result = FixVerify::verify(options, hooks);
        QVERIFY(clock.elapsed() < 15000);
        QVERIFY2(result.cancelled && !result.verified && result.reason == "Cancelled.", qPrintable(result.reason));
        QCOMPARE(int(calls().count("exec")), starts);
        QVERIFY(calls().endsWith("shutdown"));
        QVERIFY(!QFileInfo::exists(options.prefix + "/.init.pid"));
        clean();
    }
    void sweepAfterALauncherThatDied_data() {
        QTest::addColumn<bool>("building");
        QTest::newRow("while building") << true;
        QTest::newRow("during a run") << false;
    }
    void sweepAfterALauncherThatDied() {
        QFETCH(bool, building);
        if (building) QVERIFY(writeFile(t + "/tool/build.hang", ""));
        else hook("3", "hang");
        const QString pids = t + (building ? "/tool/pids" : "/pids");
        const pid_t child = ::fork();
        QVERIFY(child >= 0);
        if (child == 0) { FixVerify::verify(options, hooks); ::_exit(0); }
        const auto end = qScopeGuard([&] { ::kill(child, SIGKILL); ::waitpid(child, nullptr, 0); });
        QTRY_VERIFY_WITH_TIMEOUT(!slurp(pids).isEmpty(), 20000);
        QVERIFY(FixVerify::sweep().isEmpty()); // its owner is alive
        QVERIFY(QFileInfo::exists(folder() + "/out"));
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        if (building) QTRY_VERIFY(!alive(slurp(pids))); // the tool is interrupted and ends its step
        QVERIFY(lockable(options.prefix));

        // What is not ours stays, and so does the target of a link planted in our folder.
        const QString other = data + "/verify/0123456789ab", kept = t + "/kept";
        QVERIFY(writeFile(other + "/out/file", "x") && writeFile(other + "/record.json", R"({"owner":"someone else","running":true})"));
        QVERIFY(writeFile(data + "/verify/ffffffffffff/out/file", "x") && writeFile(kept + "/file", "x"));
        const QString ours = data + "/verify/" + folders().filter(QRegularExpression("^(?!0123456789ab|ffffffffffff)")).value(0);
        QVERIFY(QFile::link(kept, ours + "/tools"));

        const auto left = FixVerify::sweep();
        QCOMPARE(left.size(), building ? 0 : 1);
        if (!building) QVERIFY(left.first().prefix == options.prefix && left.first().launcher == launcher);
        QCOMPARE(QDir(ours).entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot), QStringList{"record.json"});
        QVERIFY(QFileInfo::exists(kept + "/file") && QFileInfo::exists(other + "/out/file") && QFileInfo::exists(data + "/verify/ffffffffffff/out/file"));
        serverGone();
        QVERIFY(FixVerify::sweep().isEmpty());
        for (const QByteArray &pid : slurp(t + "/pids").split('\n'))
            if (pid.toInt() > 0) ::kill(pid.toInt(), SIGKILL); // the app that a real guest would still be running
    }
};

QTEST_MAIN(FixVerifyTest)
#include "fixverify_test.moc"
