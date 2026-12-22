// SPDX-License-Identifier: GPL-3.0-or-later
#include "backgroundfix.h"
#include "agentrun.h"
#include "log.h"
#include "prsubmit.h"
#include <QDialog>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QWidget>
#include <QProcess>
#include <QTimer>
#include <QtConcurrent>

namespace {
constexpr qint64 MaxLog = 16 << 20, MaxProposal = 64 << 10;
// Names and the title come from the agent: one line each, so that none can pose as a line of the launcher's.
QString line(QString text) { return PrSubmission::visible(text.replace('\n', "<U+000A>")); }
QString listed(const QString &what, const QStringList &names) {
    QString result = '\n' + what + ':';
    if (names.isEmpty()) return result + " none";
    for (const QString &name : names) result += "\n  " + line(name);
    return result;
}
}
QString BackgroundFix::unavailable() { return AgentRun::unavailable(); }
BackgroundJobs *BackgroundFix::jobs() {
    static BackgroundJobs notifier;
    return &notifier;
}
QString BackgroundFix::instructions(const QString &repo, bool verifiable) {
    // A patch is built for verification from the existing build files, so it can change only what they already read.
    const QString tests = verifiable ? "Change only existing files of this library: add, delete and rename none, and edit no CMake files. "
                                   "Describe the tests in the proposal. " : "Add meaningful tests. ";
    return "Use TROUBLESHOOTING.json in the current folder (exit status, signal and loader output of a failed launch) to fix this Darling app failure. "
           "The source of " + repo + " is a git repository in ./source: make your changes there. Only the files in ./source are taken as your patch; "
           "commits, branches and git settings are ignored. You are in a sandbox: you cannot run the app, reach other hosts than your model service, "
           "or write outside this folder. Work only from source, published APIs, headers, interface metadata, loader output and process exit status. "
           "Never disassemble, decompile, inspect machine code, dump Apple symbols or add Apple apps or libraries. If a fix cannot be specified "
           "without binary inspection, explain the blocker. " + tests + "Write proposal.json in the current folder with string fields title "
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
    emit jobs()->changed();
    emit statusChanged("Preparing the source of " + request.repo + "…");
    auto *watcher = new QFutureWatcher<FixRun::Source>(this);
    connect(watcher, &QFutureWatcher<FixRun::Source>::finished, this, [this, watcher] {
        source = watcher->result(); watcher->deleteLater(); launch();
    });
    watcher->setFuture(QtConcurrent::run([repo = request.repo, base = request.base, report = QJsonDocument(request.diagnostic).toJson(), flag = cancel] {
        return FixRun::prepare(repo, report, [flag] { return flag->load(); }, {}, base);
    }));
}
void BackgroundFix::launch() {
    if (cancel->load()) return end("The fix was cancelled. No agent was started.");
    if (!source.error.isEmpty()) return end(source.error);
    // The sandbox is the boundary, so the agent may compile inside it.
    const auto command = AgentRun::sandboxed(request.agent, instructions(request.repo, request.verifiable()), source.workspace, {{}, {"Bash"}});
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
    harvest();
}
void BackgroundFix::harvest() {
    emit statusChanged("Taking the patch out of the workspace…");
    auto *watcher = new QFutureWatcher<AgentHarvest::Result>(this);
    connect(watcher, &QFutureWatcher<AgentHarvest::Result>::finished, this, [this, watcher] {
        const auto result = watcher->result(); watcher->deleteLater(); harvested(result);
    });
    watcher->setFuture(QtConcurrent::run([from = source, flag = cancel] {
        AgentHarvest::Limits limits;
        limits.cancelled = [flag] { return flag->load(); };
        return AgentHarvest::patch(from.cleanClone, from.base, from.workspace, limits);
    }));
}
void BackgroundFix::harvested(const AgentHarvest::Result &result) {
    if (cancel->load()) return end("The fix was cancelled. No patch was taken.");
    if (!result.error.isEmpty())
        return end("The agent's patch was refused: " + result.error + ". No patch was taken. The workspace is " + source.workspace + ".");
    QString error, saved;
    if (!result.patch.isEmpty()) saved = FixRun::savePatch(source.workspace, result.patch, &error);
    if (!error.isEmpty()) return end(error);
    show(result, saved);
    end((saved.isEmpty() ? QString("The agent finished without a source change.") : "The patch is saved to " + saved + ".") + " Not verified, no PR offered.");
}
void BackgroundFix::show(const AgentHarvest::Result &result, const QString &saved) {
    // proposal.json gives a title and a body, read without following anything the agent planted.
    QByteArray data; bool exists = false; QString error;
    AgentHarvest::readWorkspaceFile(source.workspace, "proposal.json", MaxProposal, &data, &exists, &error);
    const auto proposal = QJsonDocument::fromJson(data).object();
    QString text = "Not verified, no PR offered. Nothing was sent.\nRepository: " + request.repo + " at " + source.base
        + "\nPatch: " + (saved.isEmpty() ? QString("none, the agent changed no source file") : saved)
        + listed("Changed", result.changed) + listed("Look at these (CI, ignore rules, modes, names differing by case)", result.sensitive)
        + listed("Executable bit changed", result.execChanged) + listed("Left out of the patch (new binary or ignored files)", result.excluded)
        + "\n\n" + PrSubmission::visible(QString::fromUtf8(result.patch))
        + "\n\nThe agent's own description, not checked:\n" + line(proposal.value("title").toString()) + '\n' + PrSubmission::visible(proposal.value("body").toString());
    if (!error.isEmpty()) text += "\nproposal.json was not read: " + line(error);
    auto *dialog = new QDialog(qobject_cast<QWidget *>(parent()));
    dialog->setObjectName("fixResultDialog"); dialog->setWindowTitle("Agent patch, not verified"); dialog->setAttribute(Qt::WA_DeleteOnClose); dialog->resize(900, 700);
    auto *layout = new QVBoxLayout(dialog);
    auto *view = new QTextEdit; view->setObjectName("fixResult"); view->setReadOnly(true); view->setPlainText(text); layout->addWidget(view);
    auto *close = new QPushButton("Close"); layout->addWidget(close); QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::reject);
    dialog->show();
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
    emit jobs()->changed();
    LauncherLog::writeChecked("agent", message);
    emit statusChanged(message);
    emit finished(message);
}
