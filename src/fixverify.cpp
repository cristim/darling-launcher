// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverify.h"
#include "discovery.h"
#include "dyldcachestore.h"
#include "launchenv.h"
#include "log.h"
#include "nightlyruntime.h"
#include "prefixgate.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <csignal>
#include <fcntl.h>
#include <sys/prctl.h>
#include <unistd.h>

static void initToolResources() { Q_INIT_RESOURCE(fixverify_tools); } // not allowed inside a namespace

namespace {
using namespace FixVerify;
const QString kOwner = "darling-launcher fix verification";
using Cancelled = std::function<bool()>;

struct Ran {
    bool started = false, stopped = false, truncated = false, signalled = false; // stopped: by time or cancel
    int code = 0;
    double seconds = 0;
    QByteArray output, errors;
};
// Keeps at most limit bytes of output. When the time is up or the caller cancels, `stop` asks the process to end and
// then its process group is killed. Never after a normal exit: the group's number may belong to someone else by then.
Ran run(QProcess &process, const QString &program, const QStringList &args, int ms, qint64 limit, const Cancelled &cancelled = {},
        const std::function<void()> &stop = {}) {
    Ran ran;
    const auto keep = [&](QByteArray *to, const QByteArray &data) {
        const qint64 room = limit - to->size();
        if (data.size() > room) ran.truncated = true;
        to->append(data.left(qMax<qint64>(room, 0)));
    };
    const auto drain = [&] {
        keep(&ran.output, process.readAllStandardOutput());
        if (process.processChannelMode() != QProcess::MergedChannels) keep(&ran.errors, process.readAllStandardError());
    };
    if (!process.childProcessModifier()) process.setChildProcessModifier([] { ::setpgid(0, 0); });
    // Dropped as it arrives, also while `stop` waits in an event loop of its own: a busy machine reads a lot between two ticks.
    QTimer tick;
    QObject::connect(&process, &QProcess::readyReadStandardOutput, &tick, drain);
    QObject::connect(&process, &QProcess::readyReadStandardError, &tick, drain);
    tick.start(50);
    QElapsedTimer clock;
    clock.start();
    process.start(program, args);
    if (!process.waitForStarted()) { ran.errors = process.errorString().toUtf8(); return ran; }
    ran.started = true;
    const pid_t group = pid_t(process.processId());
    // QProcess::waitForFinished does not return while the process keeps writing, so an event loop waits.
    const auto ended = [&](qint64 until, const Cancelled &giveUp) {
        QEventLoop loop;
        QObject::connect(&process, &QProcess::finished, &loop, &QEventLoop::quit);
        QObject::connect(&tick, &QTimer::timeout, &loop, [&] {
            if (clock.elapsed() >= until || (giveUp && giveUp())) loop.quit();
        });
        if (process.state() != QProcess::NotRunning) loop.exec();
        return process.state() == QProcess::NotRunning;
    };
    if (!ended(ms, cancelled)) {
        ran.stopped = true;
        if (stop) { stop(); ended(clock.elapsed() + 5000, {}); }
    }
    ran.seconds = clock.elapsed() / 1000.0;
    if (ran.stopped) {
        ::kill(-group, SIGKILL);
        ended(clock.elapsed() + 5000, {});
    }
    drain();
    ran.signalled = process.exitStatus() == QProcess::CrashExit;
    ran.code = process.exitCode();
    return ran;
}

// What a guest process gets from the launcher's own environment: no tokens and no switches of another runtime.
QProcessEnvironment hostEnvironment() {
    QProcessEnvironment env;
    for (const char *name : {"PATH", "HOME", "USER", "LANG", "XDG_RUNTIME_DIR", "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY"})
        if (qEnvironmentVariableIsSet(name)) env.insert(name, qEnvironmentVariable(name));
    return env;
}

struct Library { QString variable, directory, file; }; // empty for a run without one

class Verification {
public:
    Verification(const Options &options, const Hooks &hooks) : options(options), hooks(hooks) {}
    Result run();

private:
    const Options &options;
    const Hooks &hooks;
    Result result;
    QString work;
    QJsonObject record;

    bool cancelled() const { return hooks.cancelled && hooks.cancelled(); }
    void say(const QString &message) const { if (hooks.progress) hooks.progress(message); }
    QString refusal() const;
    bool save();
    void sendShutdown() const;
    bool shutDown() const;
    QString guest(const QString &name, const Library &library, int limitMs, FixVerdict::Result *judged);
    QString buildLibraries(Library *control, Library *patched);
    QString steps();
};

QString Verification::refusal() const {
    if (!hooks.consent) return "Nothing asks for your consent.";
    if (!options.failure.valid() || options.failure.missingLibrary) return "Only a missing symbol can be verified.";
    if (!options.app.startsWith('/')) return "The app's executable is not known.";
    if (NightlyRuntime::id(options.launcher).isEmpty()) return "Only a Darling nightly can be used: the source of other runtimes is not known.";
    if (const QString broken = NightlyRuntime::error(options.launcher); !broken.isEmpty()) return broken;
    if (!QFileInfo(options.source).isDir() || !QFileInfo(options.build).isDir()) return "The component tree of this nightly is missing.";
    const QString data = LauncherDiscovery::dataRoot();
    if (data.contains(':')) return "The launcher's data folder has a ':' in its path, which dyld cannot search: " + data;
    const qint64 free = QStorageInfo(QDir(data).exists() ? data : QDir::homePath()).bytesAvailable();
    if (free < options.minFreeBytes) return "Not enough free space: " + QString::number(options.minFreeBytes >> 20) + " MB are needed in " + data + ".";
    if (!PrefixState::initialized(options.prefix)) return "The prefix is not initialized: " + options.prefix;
    return {};
}

bool Verification::save() {
    QString error;
    if (LauncherCore::writeJsonAtomic(result.record, record, &error)) return true;
    say("Cannot write " + result.record + ": " + error);
    return false;
}

// `darling shutdown` for this prefix only: DPREFIX and the runtime of the launcher that started it.
void Verification::sendShutdown() const {
    QProcessEnvironment env = hostEnvironment();
    QString error;
    if (!LaunchEnv::useRuntime(LaunchEnv::Purpose::Stop, &env, options.launcher, {}, options.prefix, &error)) return;
    QProcess process;
    process.setProcessEnvironment(env);
    ::run(process, options.launcher, {"shutdown"}, options.shutdownMs, options.outputLimit);
}

// Then until nothing of the prefix is seen. `darling shutdown` also fails when nothing runs, so only that counts.
bool Verification::shutDown() const {
    sendShutdown();
    QElapsedTimer clock;
    clock.start();
    while (PrefixState::runningOrStarting(options.prefix)) {
        if (clock.elapsed() >= options.stoppedMs) return false;
        QThread::msleep(100);
    }
    return true;
}

// One start of the app and the shutdown after it. Returns why the verification cannot go on, else empty.
QString Verification::guest(const QString &name, const Library &library, int limitMs, FixVerdict::Result *judged) {
    if (cancelled()) return "Cancelled.";
    QString why, error, note;
    QProcessEnvironment env = hostEnvironment(), shell;
    if (!LaunchEnv::forRun(LaunchEnv::RunKind::App, &env, options.prefix, DyldCacheStore::configuredRoot(), options.app.mid(1), &error, &note)
        || !LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &env, options.launcher, {}, options.prefix, &error))
        return error;
    // What NightlyRuntime::beforeStart does, without its shared lock: this prefix is locked exclusively already.
    if (const QString problem = NightlyRuntime::preflight(options.launcher, env); !problem.isEmpty()) return problem;
    if (!NightlyRuntime::recordRuntime(options.launcher, options.prefix, &error)) return error;
    // Someone else's processes: refuse, and above all do not shut them down. Asked right before the start, because a
    // darling started in a terminal knows no lock.
    if (PrefixState::runningOrStarting(options.prefix, PrefixState::systemProcFs(), &why)) return "The prefix is in use: " + why;
    say("Running the app: " + name + "…");
    record["running"] = true;
    if (!save()) return "The record of the verification cannot be written.";
    Ran ran;
    // Only the command: the client that is being stopped still counts as using the prefix.
    const auto stop = [this] { sendShutdown(); };
    {
        // Every run: the server hands its own environment to all of the guest, so it must start without the library.
        shell = env;
        LaunchEnv::stripDyld(&shell);
        QProcess process;
        process.setProcessEnvironment(shell);
        process.setProcessChannelMode(QProcess::MergedChannels);
        ran = ::run(process, options.launcher, {"shell", "/usr/bin/true"}, options.warmUpMs, options.outputLimit, hooks.cancelled, stop);
        if (!ran.started || ran.stopped || ran.signalled || ran.code != 0)
            why = "The prefix cannot be started: " + QString::fromLocal8Bit(ran.output + ran.errors).trimmed().right(500);
    }
    if (why.isEmpty() && !cancelled()) {
        env.insert("DYLD_PRINT_LIBRARIES", "1");
        env.insert("DARLING_CRASH_REPORT", "1");
        if (!library.variable.isEmpty()) env.insert(library.variable, "/Volumes/SystemRoot" + library.directory);
        QProcess process;
        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::MergedChannels);
        ran = ::run(process, options.launcher, {"exec", options.app}, limitMs, options.outputLimit, hooks.cancelled, stop);
        if (!ran.started) why = "The app cannot be started: " + QString::fromUtf8(ran.errors);
    }
    if (!shutDown()) return "The run could not be judged: the prefix could not be shut down. Something may still be running in " + options.prefix + ".";
    record["running"] = false;
    save();
    if (cancelled()) return "Cancelled.";
    if (!why.isEmpty()) return why;
    const FixVerdict::Run finished{ran.code, ran.signalled, ran.stopped, ran.truncated, QString::fromLocal8Bit(ran.output)};
    *judged = FixVerdict::judge(finished, options.failure, library.file);
    result.runs << Run{name, *judged, ran.seconds};
    QJsonArray runs = record["runs"].toArray();
    runs << QJsonObject{{"name", name}, {"kind", int(judged->kind)}, {"detail", judged->detail}, {"seconds", ran.seconds}};
    record["runs"] = runs;
    save();
    return {};
}

QString Verification::buildLibraries(Library *control, Library *patched) {
    say("Building the library without and with the patch…");
    QString tool = options.buildTool;
    if (tool.isEmpty()) {
        initToolResources();
        const QString resources = ":/launcher/verify";
        for (QDirIterator file(resources, QDir::Files, QDirIterator::Subdirectories); file.hasNext();) {
            const QString from = file.next(), to = work + "/tools" + from.mid(resources.size());
            if (!QDir().mkpath(QFileInfo(to).path()) || !QFile::copy(from, to)) return "Cannot unpack the build tool to " + to;
        }
        tool = work + "/tools/darling-verify-build.py";
    }
    const QString out = work + "/out";
    QProcess process;
    process.setProcessEnvironment(hostEnvironment());
    // Interrupted rather than killed, so that it ends its own build steps; also when the launcher dies.
    process.setChildProcessModifier([] { ::setpgid(0, 0); ::signal(SIGINT, SIG_DFL); ::prctl(PR_SET_PDEATHSIG, SIGINT); });
    const Ran ran = ::run(process, "/usr/bin/python3",
        {"-I", "-B", tool, "--nightly", LauncherDiscovery::dataRoot() + "/runtimes/" + NightlyRuntime::id(options.launcher),
         "--source", options.source, "--build", options.build, "--clone", options.clone, "--repository", options.repository,
         "--base", options.base, "--patch", options.patch, "--tree", options.tree, "--image", options.failure.expectedIn, "--out", out},
        options.buildMs, options.outputLimit, hooks.cancelled, [&process] { ::kill(pid_t(process.processId()), SIGINT); });
    if (cancelled()) return "Cancelled.";
    if (ran.stopped) return "The build took too long.";
    if (!ran.started || ran.signalled || ran.code != 0) return "The build failed: " + QString::fromUtf8(ran.errors).trimmed().right(2000);
    const QJsonObject built = QJsonDocument::fromJson(ran.output).object();
    for (const auto &[arm, library] : {std::pair{"control", control}, std::pair{"patched", patched}}) {
        const QJsonObject one = built.value(arm).toObject(), prepend = one.value("prepend").toObject();
        const QString variable = prepend.keys().value(0), below = QFileInfo(out + '/' + arm).canonicalFilePath() + '/';
        *library = {variable, QFileInfo(prepend.value(variable).toString()).canonicalFilePath(),
                    QFileInfo(one.value("binary").toString()).canonicalFilePath()};
        if ((variable != "DYLD_LIBRARY_PATH" && variable != "DYLD_FRAMEWORK_PATH") || below.size() == 1
            || !library->directory.startsWith(below) || !library->file.startsWith(library->directory + '/') || library->directory.contains(':'))
            return "The build tool did not say where its " + QString(arm) + " library is.";
    }
    return {};
}

QString Verification::steps() {
    FixVerdict::Result original;
    if (const QString why = guest("without any new library", {}, options.failureLimitMs, &original); !why.isEmpty()) return why;
    if (original.kind != FixVerdict::Kind::FailedAsReported) return FixVerdict::decide(original, {}, {}).reason;
    double longest = result.runs.last().seconds;
    Library control, patched;
    if (const QString why = buildLibraries(&control, &patched); !why.isEmpty()) return why;
    say("Waiting for your consent to run the new library…");
    const bool yes = hooks.consent();
    if (cancelled()) return "Cancelled.";
    if (!yes) return "You declined to run the new library.";
    QList<FixVerdict::Result> controls, patches;
    for (int i = 0; i < FixVerdict::kRuns; ++i) {
        const QString number = QString::number(i + 1);
        FixVerdict::Result judged;
        if (const QString why = guest("without the patch " + number, control, options.failureLimitMs, &judged); !why.isEmpty()) return why;
        controls << judged;
        if (judged.kind == FixVerdict::Kind::FailedAsReported) longest = qMax(longest, result.runs.last().seconds);
        const int limit = qBound(options.minWorkMs, int(3000 * longest), options.maxWorkMs);
        if (const QString why = guest("with the patch " + number, patched, limit, &judged); !why.isEmpty()) return why;
        patches << judged;
    }
    const FixVerdict::Verdict verdict = FixVerdict::decide(original, controls, patches);
    result.verified = verdict.verified;
    return verdict.reason;
}

Result Verification::run() {
    const auto refuse = [this](const QString &why) { result.reason = why; return result; };
    if (const QString why = refusal(); !why.isEmpty()) return refuse(why);
    QString error;
    // Exclusive until the end: every start by the launcher takes it shared, so none happens in between.
    SafeFs::Fd lock(PrefixState::lockStopped(options.prefix, "the prefix", &error));
    if (lock.fd < 0) return refuse(error);
    if (const QString journal = PrefixGate::openJournal(options.prefix); !journal.isEmpty())
        return refuse("An update of this prefix did not finish: " + options.prefix + "/" + journal);
    if (PrefixState::runningOrStarting(options.prefix, PrefixState::systemProcFs(), &error)) return refuse("The prefix is in use: " + error);
    if (const auto update = NightlyRuntime::prefixUpdate(options.launcher, options.prefix); update.needed())
        return refuse(update.message(options.prefix));

    const QString folder = LauncherDiscovery::dataRoot() + "/verify";
    work = folder + '/' + QUuid::createUuid().toString(QUuid::Id128).left(12);
    const auto mine = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner;
    if (!QDir().mkpath(folder) || !QFile::setPermissions(folder, mine) || !QDir().mkdir(work) || !QFile::setPermissions(work, mine))
        return refuse("Cannot create the verification folder " + work);
    work = QFileInfo(work).canonicalFilePath();
    QLockFile owner(work + "/owner.lock");
    owner.setStaleLockTime(0);
    result.record = work + "/record.json";
    record = {{"owner", kOwner}, {"prefix", options.prefix}, {"launcher", options.launcher}, {"image", options.failure.expectedIn},
              {"symbol", options.failure.symbol}, {"repository", options.repository}, {"base", options.base}, {"tree", options.tree},
              {"running", false}};
    if (!owner.tryLock(0) || !save()) {
        owner.unlock();
        QFile::remove(result.record);
        QDir().rmdir(work);
        result.record.clear();
        return refuse("Cannot write the verification folder " + work);
    }

    result.reason = steps();
    result.cancelled = cancelled();
    if (result.cancelled) { result.verified = false; result.reason = "Cancelled."; }
    SafeFs::Fd dir(::open(QFile::encodeName(work).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    for (const char *name : {"out", "tools"})
        if (!SafeFs::removeTree(dir.fd, name, &error)) result.leftover = "Cannot delete the built libraries in " + work + ": " + error;
    record["verified"] = result.verified;
    record["reason"] = result.reason;
    save();
    return result;
}
}

namespace FixVerify {
Result verify(const Options &options, const Hooks &hooks) { return Verification(options, hooks).run(); }

QList<Interrupted> sweep() {
    static const QRegularExpression name("\\A[0-9a-f]{12}\\z");
    QList<Interrupted> interrupted;
    for (const QFileInfo &entry : QDir(LauncherDiscovery::dataRoot() + "/verify").entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        const QString path = entry.filePath() + "/record.json";
        const QFileInfo info(path);
        if (!name.match(entry.fileName()).hasMatch() || info.isSymLink() || !info.isFile()) continue;
        QLockFile lock(entry.filePath() + "/owner.lock");
        lock.setStaleLockTime(0); // only a dead owner makes it stale
        if (!lock.tryLock(0)) continue;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) continue;
        QJsonObject record = QJsonDocument::fromJson(file.read(1 << 20)).object();
        if (record.value("owner").toString() != kOwner) continue;
        SafeFs::Fd dir(::open(QFile::encodeName(entry.filePath()).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        QString error;
        for (const char *part : {"out", "tools"})
            if (!SafeFs::removeTree(dir.fd, part, &error)) LauncherLog::write("verify", "Cannot delete the built libraries in " + entry.filePath() + ": " + error);
        if (!record.value("running").toBool()) continue;
        const QString prefix = record.value("prefix").toString();
        if (PrefixState::runningOrStarting(prefix)) { // reported at every start until it is stopped
            interrupted << Interrupted{prefix, record.value("launcher").toString()};
            continue;
        }
        record["running"] = false;
        LauncherCore::writeJsonAtomic(path, record, &error);
    }
    return interrupted;
}
}
