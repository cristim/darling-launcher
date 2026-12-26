// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "agentharvest.h"
#include "fixrun.h"
#include "fixverify.h"
#include <QJsonObject>
#include <QObject>
#include <atomic>
#include <memory>

class QProcess;
// Says when a background fix starts or ends, wherever its owner is.
class BackgroundJobs : public QObject {
    Q_OBJECT
signals:
    void changed();
};
// One background fix: prepares the source, then runs the agent through AgentRun::sandboxed(), the only way a
// background agent is started. It says how it ended and never reports a stopped run as finished.
class BackgroundFix : public QObject {
    Q_OBJECT
public:
    // base is the commit the source starts from; empty means the newest, and the result cannot be verified.
    struct Request {
        QString agent, repo;
        QJsonObject diagnostic;
        QString base{};
        // Only a missing symbol can be verified; any other fix may need new files, so the agent keeps its freedom.
        bool verifiable() const { return !base.isEmpty() && !diagnostic.value("missingSymbol").toString().isEmpty(); }
    };
    // Why no background fix can start on this system; empty when one can.
    static QString unavailable();
    static BackgroundJobs *jobs();
    static QString instructions(const QString &repo, bool verifiable = false, bool fromStore = false);
    BackgroundFix(const Request &request, QObject *parent);
    ~BackgroundFix() override;
    bool isRunning() const { return running; }
    QString workspace() const { return source.workspace; }
public slots:
    void start();
    void stop();
signals:
    void statusChanged(const QString &message);
    void finished(const QString &message);
private:
    void launch();
    void append(const QByteArray &output);
    void ended(int code, bool crashed);
    // Takes the patch out of the workspace; only after every process of the run is gone.
    void harvest();
    void harvested(const AgentHarvest::Result &result);
    // Fills in what verifying the saved patch takes; returns why it cannot be verified, else empty.
    QString verification(const AgentHarvest::Result &result, const QString &saved, FixVerify::Options *options) const;
    // Shows the saved patch and offers to verify it. Nothing here sends it anywhere.
    void show(const AgentHarvest::Result &result, const QString &saved);
    void end(const QString &message);
    Request request;
    FixRun::Source source;
    QProcess *process = nullptr;
    std::shared_ptr<std::atomic_bool> cancel = std::make_shared<std::atomic_bool>(false);
    bool running = false;
};
