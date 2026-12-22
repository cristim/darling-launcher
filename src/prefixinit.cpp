// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixinit.h"
#include "core.h"
#include "discovery.h"
#include "launchenv.h"
#include "nightlyruntime.h"
#include "prefixgate.h"
#include "prefixstate.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <memory>
#include <unistd.h>

namespace {
// A darlingserver of this user started for this prefix (argv: darlingserver <prefix> ...), or 0.
qint64 serverOf(const QString &prefix, const QString &procRoot) {
    for (const QString &pid : QDir(procRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (pid.toLongLong() <= 0 || QFileInfo(procRoot + "/" + pid).ownerId() != ::getuid()) continue;
        QFile cmdline(procRoot + "/" + pid + "/cmdline");
        if (!cmdline.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> args = cmdline.readAll().split('\0');
        if (args.size() > 1 && QFileInfo(QFile::decodeName(args[0])).fileName() == "darlingserver"
            && PrefixState::samePrefix(prefix, QFile::decodeName(args[1])))
            return pid.toLongLong();
    }
    return 0;
}
QString tail(const QByteArray &output) { return QString::fromLocal8Bit(output).trimmed().right(2000); }
}

QString PrefixInit::prefixError(const QString &prefix, const QString &source) {
    const QString mounted = QFileInfo(source).canonicalFilePath();
    if (!mounted.isEmpty() && QDir::cleanPath(prefix).startsWith(mounted + '/')) return "The prefix cannot be inside the selected source volume.";
    const QString unusable = "Choose an absolute, writable prefix path.";
    if (!QDir::isAbsolutePath(prefix) || prefix == "/" || QFileInfo(prefix).isSymLink()) return unusable;
    // Removing a nightly deletes its folder, so no prefix may live in there. What does not exist yet has no links to follow.
    QString existing = prefix, rest;
    while (!QFileInfo::exists(existing) && existing != "/") {
        rest.prepend('/' + QFileInfo(existing).fileName());
        existing = QFileInfo(existing).path();
    }
    const QString runtimes = LauncherDiscovery::dataRoot() + "/runtimes", real = QDir::cleanPath(QFileInfo(existing).canonicalFilePath() + rest);
    const QString realRuntimes = QFileInfo(runtimes).canonicalFilePath();
    if (!realRuntimes.isEmpty() && LauncherCore::within(real, realRuntimes))
        return "The prefix cannot be inside the runtimes folder: removing a nightly would delete it.";
    return QDir().mkpath(prefix) ? QString() : unusable;
}

PrefixInit::PrefixInit(const Request &request, QObject *parent) : QObject(parent), request(request) {
    init->setProcessChannelMode(QProcess::MergedChannels);
    deadline.setSingleShot(true);
    connect(&deadline, &QTimer::timeout, this, [this] { abort("Prefix initialization timed out after " + QString::number(this->request.initTimeoutMs / 1000) + " seconds."); });
    connect(init, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finish(false, "Cannot start prefix initialization: " + init->errorString());
    });
    connect(init, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
        deadline.stop();
        if (!running || stopping) return;
        if (reason.isEmpty() && code == 0 && exit == QProcess::NormalExit) {
            finish(true, "The prefix is ready: " + this->request.prefix);
            return;
        }
        if (reason.isEmpty())
            reason = "Prefix initialization failed (" + (exit == QProcess::NormalExit ? "exit " + QString::number(code) : QString("crashed")) + "): " + tail(init->readAll());
        stopPrefix();
    });
}

PrefixInit::~PrefixInit() {
    if (!abandoned) delete init;
}

void PrefixInit::start() {
    running = true;
    environment = QProcessEnvironment::systemEnvironment();
    LaunchEnv::stripDyld(&environment);
    QString error;
    if (!LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &environment, request.launcher, request.runtimeRoot, request.prefix, &error)) { finish(false, error); return; }
    verifying = true;
    if (const QString nightly = NightlyRuntime::id(request.launcher); !nightly.isEmpty()) emit checking("Checking the files of " + nightly + "…");
    NightlyRuntime::beforeStartAsync(request.launcher, request.prefix, environment, this, [this](std::unique_ptr<PrefixGate::Start> gate, const QString &why) {
        verifying = false;
        if (!running) return; // cancelled meanwhile
        if (!gate) { finish(false, why); return; }
        serverWasRunning = serverOf(request.prefix, request.procRoot) != 0;
        emit progress("Initializing the prefix " + request.prefix + "…");
        init->setProcessEnvironment(environment);
        deadline.start(request.initTimeoutMs);
        gate.release()->follow(init);
        init->start(request.launcher, {"shell", "/usr/bin/true"});
    });
}

void PrefixInit::cancel() { abort("Prefix initialization cancelled."); }

void PrefixInit::abort(const QString &why) {
    if (!running || stopping || !reason.isEmpty()) return;
    if (verifying) { finish(false, why + " Nothing was started."); return; } // nothing to kill or shut down
    reason = why;
    // Our own child; its finished handler shuts the prefix down.
    if (request.kill) request.kill(init);
    else init->kill();
    // A process that survives the kill (stuck in the kernel, or not ours to signal) must not keep Cancel from ending.
    QTimer::singleShot(request.killGraceMs, this, [this] {
        if (!running || stopping) return;
        abandoned = true;
        reason += " The launcher did not exit when killed and was left running.";
        stopPrefix();
    });
}

void PrefixInit::stopPrefix() {
    stopping = true;
    if (serverWasRunning) { report("A container was already running in this prefix, so it was not shut down."); return; }
    emit progress(reason + " Shutting the prefix down…");
    // No parent: a shutdown that hangs is left running, not killed with this object.
    auto *shutdown = new QProcess;
    shutdown->setProcessChannelMode(QProcess::MergedChannels);
    shutdown->setProcessEnvironment(environment);
    auto *limit = new QTimer(shutdown);
    limit->setSingleShot(true);
    const auto reported = std::make_shared<bool>(false);
    const auto once = [this, reported, limit](const QString &result) {
        if (*reported) return;
        *reported = true;
        limit->stop();
        report(result);
    };
    connect(limit, &QTimer::timeout, this, [once] { once("Prefix shutdown timed out and was left running; shut the prefix down by hand."); });
    connect(shutdown, &QProcess::errorOccurred, this, [once, shutdown](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        once("Cannot start prefix shutdown: " + shutdown->errorString());
        shutdown->deleteLater();
    });
    connect(shutdown, &QProcess::finished, this, [this, once, shutdown](int code, QProcess::ExitStatus exit) {
        once(code == 0 && exit == QProcess::NormalExit ? QString("Prefix shutdown completed.")
             // `darling shutdown` also fails when there is nothing to stop.
             : !serverOf(request.prefix, request.procRoot) ? QString("Nothing was left running in the prefix.")
             : "Prefix shutdown failed (exit " + QString::number(code) + "): " + tail(shutdown->readAll()));
    });
    connect(shutdown, &QProcess::finished, shutdown, &QObject::deleteLater);
    limit->start(request.shutdownTimeoutMs);
    shutdown->start(request.launcher, {"shutdown"});
}

void PrefixInit::report(const QString &shutdownResult) {
    QString message = reason + "\n" + shutdownResult;
    if (const qint64 pid = serverOf(request.prefix, request.procRoot))
        message += "\ndarlingserver (process " + QString::number(pid) + ") is still running for this prefix.";
    finish(false, message + "\nThe prefix is kept: " + request.prefix);
}

void PrefixInit::finish(bool ok, const QString &message) {
    if (!running) return;
    running = stopping = false;
    deadline.stop();
    emit finished(ok, message);
}
