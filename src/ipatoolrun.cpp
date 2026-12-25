// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipatoolrun.h"
#include "log.h"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDirIterator>
#include <QFileInfo>
#include <QMetaEnum>
#include <QUuid>
#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>

namespace {
bool runnable(const QString &tool) {
    const QFileInfo file(tool);
    return file.isAbsolute() && file.isFile() && file.isExecutable();
}

qint64 sizeBelow(const QString &folder) {
    qint64 bytes = 0;
    for (QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();) {
        it.next();
        bytes += it.fileInfo().size();
    }
    return bytes;
}
}

namespace IpaTool {
Runner::Runner(const Options &options, QObject *parent) : QObject(parent), options(options) {
    connect(&timer, &QTimer::timeout, this, &Runner::tick);
}

Runner::~Runner() { cancel(); }

bool Runner::start(const Command &c, Reply *failure) {
    *failure = {};
    if (process || c.type() == Command::Type::None) {
        failure->message = "Another ipatool call is running, or there is nothing to run.";
        return false;
    }
    if (!runnable(options.tool)) {
        failure->state = State::ToolMissing;
        failure->message = "ipatool is not installed.";
        return false;
    }
    command = c;
    output.clear();
    stopped.clear();
    process = std::make_unique<QProcess>();
    // A group of its own, so that everything it starts ends with it; and it does not outlive the launcher.
    process->setChildProcessModifier([] { ::setpgid(0, 0); ::prctl(PR_SET_PDEATHSIG, SIGKILL); });
    process->setStandardInputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    connect(process.get(), &QProcess::readyReadStandardOutput, this, &Runner::read);
    connect(process.get(), &QProcess::finished, this, &Runner::complete);
    process->start(options.tool, command.arguments());
    if (!process->waitForStarted()) {
        failure->state = State::ToolMissing; // damaged: it has to be fetched again
        failure->message = "ipatool cannot be started.";
        process.reset();
        return false;
    }
    bytes = command.outputDir().isEmpty() ? 0 : sizeBelow(command.outputDir());
    clock.start();
    timer.start(options.pollMs);
    return true;
}

void Runner::tick() {
    if (command.type() == Command::Type::Download) {
        const qint64 now = sizeBelow(command.outputDir());
        const bool grew = now > bytes;
        bytes = now; // it also shrinks, when the tool replaces the file
        if (grew) {
            clock.restart();
            emit progress(now);
            return;
        }
        if (clock.elapsed() < options.stallMs) return;
        stopped = "The download stopped making progress.";
    } else {
        if (clock.elapsed() < options.timeoutMs) return;
        stopped = "ipatool did not answer in time.";
    }
    complete();
}

void Runner::read() {
    if (!process || !stopped.isEmpty()) return;
    output += process->readAllStandardOutput();
    if (output.size() <= kMaxOutputBytes) return;
    stopped = "ipatool printed too much.";
    complete();
}

void Runner::complete() {
    if (!process) return;
    if (stopped.isEmpty()) read();
    if (!process) return; // read() ended it
    Reply reply;
    if (!stopped.isEmpty()) reply.message = stopped;
    else reply = parse(command, output, process->exitStatus() == QProcess::NormalExit ? process->exitCode() : -1);
    finish(reply);
}

void Runner::cancel() {
    timer.stop();
    if (!process) return;
    process->disconnect(this);
    // Not after it has been reaped: the number may belong to someone else by then.
    if (process->state() != QProcess::NotRunning) {
        ::kill(-pid_t(process->processId()), SIGKILL);
        process->waitForFinished(5000);
    }
    process.release()->deleteLater(); // this may run inside one of its signals
    output.clear();
}

void Runner::finish(const Reply &reply) {
    cancel();
    // Only the kind of call and its state: the message, the output and the account stay out of the log.
    const char *call = command.type() == Command::Type::AuthInfo ? "auth info" : command.type() == Command::Type::Purchase ? "purchase"
                       : command.type() == Command::Type::Download ? "download" : "list-purchases";
    LauncherLog::write("ipatool", QString("%1: state %2").arg(call).arg(int(reply.state)));
    emit finished(reply); // last: a receiver may start the next call
}

KeyringCheck secretServiceCheck(const QString &busAddress, int timeoutMs) {
    return [busAddress, timeoutMs](QObject *context, std::function<void(const QString &)> done) {
        const QDBusConnection bus = busAddress.isEmpty() ? QDBusConnection::sessionBus()
            : QDBusConnection::connectToBus(busAddress, QUuid::createUuid().toString());
        if (!bus.isConnected()) return done("There is no session bus.");
        const QString service = "org.freedesktop.secrets", path = "/org/freedesktop/secrets";
        // The two calls ipatool itself makes to decide whether it can use the Secret Service.
        const auto call = [bus, context, timeoutMs](const QDBusMessage &message, std::function<void(const QDBusMessage &)> next) {
            auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, timeoutMs), context);
            QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context, [next, watcher] {
                watcher->deleteLater();
                next(watcher->reply());
            });
        };
        const auto failed = [](const QDBusMessage &reply) {
            return reply.type() != QDBusMessage::ErrorMessage ? QString()
                : "The desktop keyring (Secret Service) does not answer: " + reply.errorName();
        };
        QDBusMessage open = QDBusMessage::createMethodCall(service, path, "org.freedesktop.Secret.Service", "OpenSession");
        open << QString("plain") << QVariant::fromValue(QDBusVariant(QString()));
        call(open, [bus, service, path, call, failed, done](const QDBusMessage &opened) {
            if (const QString error = failed(opened); !error.isEmpty()) return done(error);
            const auto session = opened.arguments().value(1).value<QDBusObjectPath>().path();
            QDBusMessage list = QDBusMessage::createMethodCall(service, path, "org.freedesktop.DBus.Properties", "Get");
            list << QString("org.freedesktop.Secret.Service") << QString("Collections");
            call(list, [bus, service, session, failed, done](const QDBusMessage &listed) {
                if (!session.isEmpty())
                    bus.asyncCall(QDBusMessage::createMethodCall(service, session, "org.freedesktop.Secret.Session", "Close"));
                done(failed(listed));
            });
        });
    };
}

void signIn(const QString &tool, const KeyringCheck &check, QObject *context, std::function<void(const QString &)> done,
            const QString &terminal) {
    if (!runnable(tool)) return done("ipatool is not installed.");
    check(context, [tool, terminal, done](const QString &error) {
        if (!error.isEmpty()) return done("Sign-in needs a desktop keyring. " + error);
        // Nothing secret here: the tool asks for the account, password and code itself, in the terminal.
        if (!QProcess::startDetached(terminal, {"--hold", "--", tool, "auth", "login"}))
            return done("Cannot open a terminal with " + terminal + ".");
        done({});
    });
}
}
