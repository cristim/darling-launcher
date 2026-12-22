// SPDX-License-Identifier: GPL-3.0-or-later
#include "backgroundfix.h"
#include "agentharvest.h"
#include "agentrun.h"
#include "log.h"
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QProcess>
#include <QTimer>
#include <QtConcurrent>

namespace {
constexpr qint64 MaxLog = 16 << 20;
}
QString BackgroundFix::unavailable() { return AgentRun::unavailable(); }
QString BackgroundFix::instructions(const QString &repo) {
    return "Use TROUBLESHOOTING.json in the current folder (exit status, signal and loader output of a failed launch) to fix this Darling app failure. "
           "The source of " + repo + " is a git repository in ./source: make your changes there. Only the files in ./source are taken as your patch; "
           "commits, branches and git settings are ignored. You are in a sandbox: you cannot run the app, reach other hosts than your model service, "
           "or write outside this folder. Work only from source, published APIs, headers, interface metadata, loader output and process exit status. "
           "Never disassemble, decompile, inspect machine code, dump Apple symbols or add Apple apps or libraries. If a fix cannot be specified "
           "without binary inspection, explain the blocker. Add meaningful tests. Write proposal.json in the current folder with string fields title "
           "and body, and say in the body what is unproven: nothing you did is verified.";
}
BackgroundFix::BackgroundFix(const Request &value, QObject *parent) : QObject(parent), request(value) { setObjectName("backgroundFix"); }
BackgroundFix::~BackgroundFix() {
    cancel->store(true);
    if (!process || process->state() == QProcess::NotRunning) return;
    process->disconnect(this);
    process->terminate();
    if (!process->waitForFinished(15000)) process->kill();
}
void BackgroundFix::start() {
    if (running) return;
    running = true;
    emit statusChanged("Preparing the source of " + request.repo + "…");
    auto *watcher = new QFutureWatcher<FixRun::Source>(this);
    connect(watcher, &QFutureWatcher<FixRun::Source>::finished, this, [this, watcher] {
        source = watcher->result(); watcher->deleteLater(); launch();
    });
    watcher->setFuture(QtConcurrent::run([repo = request.repo, report = QJsonDocument(request.diagnostic).toJson(), flag = cancel] {
        return FixRun::prepare(repo, report, [flag] { return flag->load(); });
    }));
}
void BackgroundFix::launch() {
    if (cancel->load()) return end("The fix was cancelled. No agent was started.");
    if (!source.error.isEmpty()) return end(source.error);
    // The sandbox is the boundary, so the agent may compile inside it.
    const auto command = AgentRun::sandboxed(request.agent, instructions(request.repo), source.workspace, {{}, {"Bash"}});
    if (!command.valid()) return end(command.error);
    process = new QProcess(this);
    process->setProgram(command.program);
    process->setArguments(command.arguments);
    process->setProcessEnvironment(command.environment);
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::readyRead, this, [this] { append(process->readAll()); });
    connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) { ended(code, status != QProcess::NormalExit); });
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) end("The sandboxed agent could not be started: " + process->errorString());
    });
    process->start();
    process->write(command.input);
    process->closeWriteChannel();
    emit statusChanged(request.agent + " is working in " + source.workspace + "." + (command.warning.isEmpty() ? QString() : " " + command.warning));
}
// The agent writes this folder too, so the log is opened without following anything it planted there.
void BackgroundFix::append(const QByteArray &output) {
    QString error;
    AgentHarvest::appendWorkspaceFile(source.workspace, "AGENT.log", output, MaxLog, &error);
}
void BackgroundFix::ended(int code, bool crashed) {
    append(process->readAll());
    const QString none = " No patch was taken. The agent's output is in " + source.workspace + "/AGENT.log.";
    if (cancel->load()) return end("The fix was cancelled." + none);
    if (crashed) return end("The agent run was stopped before it finished." + none);
    if (code == AgentRun::kOutOfMemoryExit) return end("The agent run ran out of memory." + none);
    if (code == AgentRun::kTimedOutExit) return end("The agent run timed out." + none);
    if (code != 0) return end("The agent run failed (exit " + QString::number(code) + ")." + none);
    end("The agent finished in " + source.workspace + ". Not verified, no PR offered.");
}
void BackgroundFix::stop() {
    if (!running) return;
    cancel->store(true);
    emit statusChanged("Stopping the fix…");
    if (!process || process->state() == QProcess::NotRunning) return;
    // The proxy ends the sandbox and removes the credential copy on SIGTERM.
    process->terminate();
    QTimer::singleShot(15000, process, &QProcess::kill);
}
void BackgroundFix::end(const QString &message) {
    running = false;
    LauncherLog::writeChecked("agent", message);
    emit statusChanged(message);
    emit finished(message);
}
