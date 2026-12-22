// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTimer>
#include <functional>

// Initializes a prefix (`darling shell /usr/bin/true`) under a deadline. A failed, timed out or cancelled run is
// followed by a bounded `darling shutdown`. The prefix is always kept, and nothing but the launcher processes this
// object started is ever signalled: a darlingserver that survives is only reported.
class PrefixInit : public QObject {
    Q_OBJECT
public:
    struct Request {
        QString launcher, runtimeRoot, prefix;
        int initTimeoutMs = 120000, shutdownTimeoutMs = 5000;
        QString procRoot = QStringLiteral("/proc");
        int killGraceMs = 5000;
        std::function<void(QProcess *)> kill; // test seam: how the launcher is killed
    };
    // Why <prefix> cannot be initialized, or empty; creates the folder. <source> is the selected macOS volume.
    static QString prefixError(const QString &prefix, const QString &source);
    explicit PrefixInit(const Request &request, QObject *parent = nullptr);
    ~PrefixInit() override;
    void start();
    void cancel();
    bool isRunning() const { return running; }
signals:
    void progress(const QString &message);
    void checking(const QString &message); // before anything is run; progress() follows only if it passes
    void finished(bool ok, const QString &message);
private:
    void abort(const QString &why);
    void stopPrefix();
    void report(const QString &shutdownResult);
    void finish(bool ok, const QString &message);
    Request request;
    QProcess *init = new QProcess; // no parent: one that survives its kill is left, not waited for
    QTimer deadline;
    QString reason;
    QProcessEnvironment environment;
    bool running = false, stopping = false, serverWasRunning = false, abandoned = false, verifying = false;
};
