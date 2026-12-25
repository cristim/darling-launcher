// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ipatool.h"
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <functional>
#include <memory>

// Runs ipatool without a shell, and starts its sign-in in a terminal.
namespace IpaTool {
// One call at a time. A start() that returns true ends in one finished() signal unless it is cancelled. A cancel or
// a limit ends the tool's whole process group.
class Runner : public QObject {
    Q_OBJECT
public:
    struct Options {
        QString tool;                  // IpaToolInstall::toolPath()
        int timeoutMs = 5 * 60 * 1000; // of every call but a download
        int stallMs = 5 * 60 * 1000;   // of a download: its folder has not grown for this long
        int pollMs = 500;
    };
    explicit Runner(const Options &options, QObject *parent = nullptr);
    ~Runner() override;
    bool start(const Command &command, Reply *failure); // false: nothing runs, *failure says why
    void cancel();

signals:
    void progress(qint64 bytes); // of a download, so far
    void finished(const IpaTool::Reply &reply);

private:
    void tick();
    void read();
    void complete();
    void finish(const Reply &reply);

    Options options;
    Command command;
    std::unique_ptr<QProcess> process;
    QByteArray output;
    QTimer timer;
    QElapsedTimer clock; // since the start, or since a download's folder last grew
    qint64 bytes = 0;
    QString stopped;     // why the tool was stopped here
};

// Calls done once, with why the desktop keyring cannot be used, or with nothing. Not after context is gone.
using KeyringCheck = std::function<void(QObject *context, std::function<void(const QString &error)> done)>;
// Asks the Secret Service on the session bus; busAddress is for tests.
KeyringCheck secretServiceCheck(const QString &busAddress = {}, int timeoutMs = 5000);
// Opens `ipatool auth login` in a terminal, only after the keyring check passed. done gets why it was not opened.
// No end is reported: the terminal gives none.
void signIn(const QString &tool, const KeyringCheck &check, QObject *context, std::function<void(const QString &error)> done,
            const QString &terminal = "xdg-terminal-exec");
}
