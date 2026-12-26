// SPDX-License-Identifier: GPL-3.0-or-later
#include "backgroundfix.h"
#include "agentrun.h"
#include "componenttree.h"
#include "core.h"
#include "fixverifypanel.h"
#include "log.h"
#include "nightlyruntime.h"
#include "prdialog.h"
#include "prsubmit.h"
#include <QDialog>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
#include <QRegularExpression>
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
// Stays open while a verification runs: closing it would have to wait for the app to shut down.
class ResultDialog : public QDialog {
public:
    using QDialog::QDialog;
    FixVerifyPanel *panel = nullptr;
    void reject() override { if (!panel->isRunning()) QDialog::reject(); }
};
}
QString BackgroundFix::unavailable() { return AgentRun::unavailable(); }
BackgroundJobs *BackgroundFix::jobs() {
    static BackgroundJobs notifier;
    return &notifier;
}
QString BackgroundFix::instructions(const QString &repo, bool verifiable, bool fromStore) {
    // A patch is built for verification from the existing build files, so it can change only what they already read.
    const QString tests = verifiable ? "Change only existing files of this library: add, delete and rename none, and edit no CMake files. "
                                   "Describe the tests in the proposal. " : "Add meaningful tests. ";
    return "Use TROUBLESHOOTING.json in the current folder (exit status, signal and loader output of a failed launch) to fix this Darling app failure. "
           "The source of " + repo + " is a git repository in ./source: make your changes there. Only the files in ./source are taken as your patch; "
           "commits, branches and git settings are ignored. You are in a sandbox: you cannot run the app, reach other hosts than your model service, "
           "or write outside this folder. Work only from source, published APIs, headers, interface metadata, loader output and process exit status. "
           "Never disassemble, decompile, inspect machine code, dump Apple symbols or add Apple apps or libraries. If a fix cannot be specified "
           "without binary inspection, explain the blocker. The loader names only the first missing symbol: also define constants of "
           "the same group that the same header declares and nothing defines. Add another function only if public documentation specifies "
           "its behaviour and you implement it; never add a stub that only returns. For a constant whose value no public source gives, use the value Darling "
           "already has for it elsewhere, or choose one, and say in the body that it is Darling's choice. " + tests + "Write proposal.json in the current folder with string fields title "
           "and body, and say in the body what is unproven: nothing you did is verified."
           + (fromStore ? QString(" ") + kStoreAppRule : QString());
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
    const auto command = AgentRun::sandboxed(request.agent, instructions(request.repo, request.verifiable(), request.diagnostic.value("origin").toString() == "app-store"),
                                              source.workspace, {{}, {"Bash"}});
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
QString BackgroundFix::verification(const AgentHarvest::Result &result, const QString &saved, FixVerify::Options *options) const {
    const auto told = [this](const char *field) { return request.diagnostic.value(QLatin1String(field)).toString(); };
    if (saved.isEmpty()) return "there is no patch.";
    if (told("missingSymbol").isEmpty()) return "only a fix for a missing symbol can be verified, not one for another kind of failure.";
    // Both come from the app's output and are quoted in the PR.
    if ((told("missingSymbol") + told("missingLibrary")).contains(QRegularExpression("[`<]"))) return "the names in the failure are not those of a symbol and a library.";
    // Read again: the tree may have changed or gone while the agent worked.
    const ComponentTree::Tree tree = ComponentTree::read(told("launcher"));
    QString why;
    const QString base = tree.base(request.repo, &why);
    if (base.isEmpty()) return why;
    if (base != source.base) return "the source did not start from the commit " + tree.nightly + " was built from.";
    options->prefix = told("prefix"); options->launcher = told("launcher");
    if (!told("executable").isEmpty()) options->app = '/' + told("bundle") + "/Contents/MacOS/" + told("executable");
    options->failure = {told("missingSymbol"), {}, told("missingLibrary")};
    options->source = tree.folder + "/source"; options->build = tree.folder + "/build";
    options->clone = source.cleanClone; options->repository = request.repo; options->base = base;
    options->patch = saved; options->tree = result.tree;
    return {};
}
void BackgroundFix::show(const AgentHarvest::Result &result, const QString &saved) {
    // proposal.json gives a title and a body, read without following anything the agent planted.
    QByteArray data; bool exists = false; QString error;
    AgentHarvest::readWorkspaceFile(source.workspace, "proposal.json", MaxProposal, &data, &exists, &error);
    const auto proposal = QJsonDocument::fromJson(data).object();
    QString text = "Nothing was sent and no PR is offered.\nRepository: " + request.repo + " at " + source.base
        + "\nPatch: " + (saved.isEmpty() ? QString("none, the agent changed no source file") : saved)
        + listed("Changed", result.changed) + listed("Look at these (CI, ignore rules, modes, names differing by case)", result.sensitive)
        + listed("Executable bit changed", result.execChanged) + listed("Left out of the patch (new binary or ignored files)", result.excluded)
        + "\n\n" + PrSubmission::visible(QString::fromUtf8(result.patch))
        + "\n\nThe agent's own description, not checked:\n" + line(proposal.value("title").toString()) + '\n' + PrSubmission::visible(proposal.value("body").toString());
    if (!error.isEmpty()) text += "\nproposal.json was not read: " + line(error);
    auto *dialog = new ResultDialog(qobject_cast<QWidget *>(parent()));
    dialog->setObjectName("fixResultDialog"); dialog->setWindowTitle("Agent patch"); dialog->setAttribute(Qt::WA_DeleteOnClose); dialog->resize(900, 700);
    auto *layout = new QVBoxLayout(dialog);
    auto *view = new QTextEdit; view->setObjectName("fixResult"); view->setReadOnly(true); view->setPlainText(text); layout->addWidget(view);
    FixVerify::Options options;
    const QString off = verification(result, saved, &options);
    dialog->panel = new FixVerifyPanel(options, off); layout->addWidget(dialog->panel);
    // This window can outlive the app it was made for: another one of that bundle may be there by now.
    dialog->panel->refusal = [prefix = options.prefix, bundle = request.diagnostic.value("bundle").toString()] {
        return LauncherCore::startRefusal(prefix, bundle);
    };
    auto *close = new QPushButton("Close"); layout->addWidget(close); QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::reject);
    QObject::connect(dialog->panel, &FixVerifyPanel::runningChanged, close, &QWidget::setDisabled);
    auto *offer = new QPushButton("Draft PR…"); offer->setObjectName("offerDraftPr"); offer->setEnabled(false);
    offer->setToolTip("Only a verified patch can become a PR."); layout->insertWidget(layout->indexOf(close), offer);
    QObject::connect(dialog->panel, &FixVerifyPanel::runningChanged, offer, [offer] { offer->setEnabled(false); });
    QObject::connect(dialog->panel, &FixVerifyPanel::judged, offer, &QWidget::setEnabled);
    const QString symbol = options.failure.symbol, library = options.failure.expectedIn, runs = QString::number(FixVerdict::kRuns);
    const PrSubmission::Request pr{request.repo, "fix/" + result.tree.left(12), proposal.value("title").toString(), proposal.value("body").toString(), result, source.base,
        {result.tree, "This patch was written by an AI agent (" + request.agent + ") and tested by darling-launcher on " + NightlyRuntime::id(options.launcher)
            + ".\n\nAn app failed to start because `" + symbol + "` is missing in `" + library + "`. The library was built from " + source.base + " without and with this patch, and the app was started "
            + runs + " times with each. Without the patch it failed the same way every time. With it, that failure never came back: the app exited normally or was still running when its time was up. "
              "Nothing else was tested."}};
    QObject::connect(offer, &QPushButton::clicked, dialog, [dialog, pr, symbol, library] { (new DraftPrDialog(pr, PrSearch::terms(symbol, {library}), dialog))->open(); });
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
