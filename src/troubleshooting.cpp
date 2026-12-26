// SPDX-License-Identifier: GPL-3.0-or-later
#include "troubleshooting.h"
#include "launchenv.h"
#include "agentrun.h"
#include "componenttree.h"
#include "log.h"
#include "prsearch.h"
#include "core.h"
#include "discovery.h"
#include "prefixbuilder.h"
#include "nightlyruntime.h"
#include <QComboBox>
#include <QCheckBox>
#include <QDesktopServices>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QTimer>
#include <QTextBrowser>
#include <QTextEdit>
#include <QTextDocument>
#include <QUuid>
#include <QVBoxLayout>
#include <QPointer>
#include <QGroupBox>
#include <QMainWindow>
#include <QStatusBar>
#include <QSettings>
#include <QDialogButtonBox>
namespace {
// One failure: an app in a prefix, and the library it lacks.
QString failureKey(const QJsonObject &data) {
    return data.value("prefix").toString() + '\n' + data.value("bundle").toString() + '\n' + data.value("missingLibrary").toString();
}
class IssueApprovalDialog : public QDialog {
public:
    using QDialog::QDialog;
    ~IssueApprovalDialog() override { for (auto *process : findChildren<QProcess *>()) process->disconnect(); }
    void done(int result) override {
        for (auto *process : findChildren<QProcess *>()) if (process->state() != QProcess::NotRunning) return;
        QDialog::done(result);
    }
};
void addExistingPrs(QVBoxLayout *layout, const PrSearch::Result &result) {
    QString html = PrSubmission::visible(result.summary()).toHtmlEscaped();
    for (const auto &pr : result.found)
        html += "<p><a href=\"" + pr.url.toHtmlEscaped() + "\">" + (pr.isPr ? "Review or test PR " : "Read issue ") + PrSubmission::visible(pr.repo + " #" + QString::number(pr.number) + " (" + pr.state + ")").toHtmlEscaped()
                + "</a> " + PrSubmission::visible(pr.title).toHtmlEscaped() + "</p>";
    auto *list = new QTextBrowser; list->setObjectName("existingPrs"); list->setOpenExternalLinks(true); list->setHtml(html); list->setMaximumHeight(160); layout->addWidget(list);
}
}
QStringList LauncherTroubleshooting::agents() {
    QStringList result;
    for (const QString &name : {"claude", "codex", "opencode"}) if (!QStandardPaths::findExecutable(name).isEmpty()) result << name;
    return result;
}
QStringList LauncherTroubleshooting::fixAgents() {
    QStringList result = agents();
    if (!QStandardPaths::findExecutable("agy").isEmpty()) result.insert(result.size() - (result.contains("opencode") ? 1 : 0), "agy");
    return result;
}
QStringList LauncherTroubleshooting::agentArguments(const QString &agent, const QString &prompt) {
    if (agent == "opencode") return {"--prompt", prompt};
    if (agent == "codex") return {"--model", "gpt-6.1-sol", "--config", "model_reasoning_effort=\"low\"", prompt};
    if (agent == "claude") return {prompt};
    return {};
}
QStringList LauncherTroubleshooting::backgroundArguments(const QString &agent, const QString &prompt, const AgentAccess &access) {
    if (agent == "codex") return {"exec", "--sandbox", "workspace-write", "--skip-git-repo-check", "--model", "gpt-6.1-sol", "--config", "model_reasoning_effort=\"low\"", "--json", prompt};
    if (agent == "claude") {
        if (access.directories.isEmpty()) return {"--print", "--permission-mode", "acceptEdits", prompt};
        QStringList tools{"Read", "Edit", "Write", "Glob", "Grep"}; tools += access.tools;
        QStringList result{"--print", "--permission-mode", "acceptEdits", "--allowedTools", tools.join(',')};
        for (const QString &dir : access.directories) if (!dir.isEmpty()) result << "--add-dir" << dir;
        return result << "--" << prompt;
    }
    if (agent == "opencode") return {"run", "--format", "json", prompt};
    return {};
}
LauncherTroubleshooting::AgentTools LauncherTroubleshooting::prepareAgentTools(const QJsonObject &diagnostic, const QString &workspace, const QString &clone) {
    AgentTools tools;
    const QString prefix = diagnostic.value("prefix").toString(), runtime = diagnostic.value("runtime").toString(), launcher = diagnostic.value("launcher").toString(), bundle = diagnostic.value("bundle").toString(), executable = diagnostic.value("executable").toString();
    const QRegularExpression safe("^[A-Za-z0-9_./ +@%:=,-]+$");
    tools.error = NightlyRuntime::error(launcher);
    if (const auto update = NightlyRuntime::prefixUpdate(launcher, prefix); tools.error.isEmpty() && update.needed()) tools.error = update.message(prefix);
    if (!tools.error.isEmpty()) return tools;
    const QString lock = LauncherPrefix::heavyBuildLock(&tools.error);
    if (lock.isEmpty()) return tools;
    for (const QString &value : {prefix, runtime, launcher, bundle, executable, workspace, clone, lock})
        if (!value.isEmpty() && (!safe.match(value).hasMatch() || value.contains(".."))) { tools.error = "A path or app name contains characters that cannot be handed safely to an agent."; return tools; }
    tools.directory = LauncherDiscovery::dataRoot() + "/agent-tools/" + QFileInfo(workspace).fileName();
    if (!QDir().mkpath(tools.directory)) { tools.error = "Cannot create the agent tool directory."; return tools; }
    const QString q = "'";
    const QString backups = prefix + "/.darling-launcher/backups/" + QFileInfo(workspace).fileName();
    auto write = [&](const QString &name, const QString &body, const QString &shell = "/bin/sh") {
        const QString path = tools.directory + "/" + name; QFile::remove(path); QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(("#!" + shell + "\nset -eu\n" + body).toUtf8()) < 0 || !file.commit() || !QFile::setPermissions(path, QFile::ReadOwner | QFile::ExeOwner)) { tools.error = "Cannot write " + path; return QString(); }
        return path;
    };
    const QString mode = NightlyRuntime::id(launcher).isEmpty() ? "" : " DARLING_ROOTLESS=1";
    // The agent's environment may hold its API key: Darling gets what an app started by the launcher would.
    tools.run = write("run-in-prefix.sh", (mode.isEmpty() ? QString() : QString("unset DARLING_NONROOT\n")) + LaunchEnv::keepForAppsShell()
        + "exec env -i \"${kept[@]}\" DPREFIX=" + q + prefix + q + " DARLING_INSTALL_PREFIX=" + q + runtime + q + mode + " timeout 60 " + q + launcher + q + " exec " + q + "/" + bundle + "/Contents/MacOS/" + executable + q + "\n", "/bin/bash -p"); // -p: no BASH_ENV, no exported functions
    tools.build = write("build.sh", "case \"${1:-}\" in\n configure) exec cmake -S " + q + workspace + "/darling" + q + " -B " + q + workspace + "/build" + q + " -G Ninja ;;\n build) exec flock -w 1800 " + q + lock + q + " cmake --build " + q + workspace + "/build" + q + " --parallel 1 ;;\n *) echo 'usage: build.sh configure|build' >&2; exit 2 ;;\nesac\n");
    tools.deploy = write("deploy.sh", "[ $# -eq 2 ] || { echo 'usage: deploy.sh <file inside workspace> <relative path inside prefix>' >&2; exit 2; }\n"
        "src=$(realpath -e -- \"$1\"); rel=$2; pfx=$(realpath -m -- " + q + prefix + q + ")\n"
        "case \"$rel\" in /*|*..*) echo 'use a plain relative path inside the prefix' >&2; exit 2;; esac\n"
        "case \"$src\" in " + q + workspace + q + "/*) ;; *) echo 'source must be inside the agent workspace' >&2; exit 2;; esac\n"
        "exe=$(realpath -m -- \"$pfx\"/" + q + bundle + q + "/Contents/MacOS/" + q + executable + q + ")\n"
        "dest=\"$pfx/$rel\"; parent=$(realpath -m -- \"$(dirname -- \"$dest\")\"); full=\"$parent/$(basename -- \"$dest\")\"\n"
        "case \"$parent\" in \"$pfx\"|\"$pfx\"/*) ;; *) echo 'destination escapes the prefix' >&2; exit 2;; esac\n"
        "case \"$full\" in \"$pfx/.darling-launcher\"|\"$pfx/.darling-launcher/\"*|\"$exe\") echo 'refusing to replace launcher metadata or the failing app itself' >&2; exit 2;; esac\n"
        "backup=\"$pfx/.darling-launcher/backups/" + QFileInfo(workspace).fileName() + "/$rel\"\n"
        "if [ -e \"$full\" ] && [ ! -e \"$backup\" ]; then mkdir -p -- \"$(dirname -- \"$backup\")\"; cp -a -- \"$full\" \"$backup\"; fi\n"
        "mkdir -p -- \"$parent\"; [ ! -L \"$full\" ] || rm -f -- \"$full\"\n"
        "cp -a --remove-destination -- \"$src\" \"$full\"\nprintf '%s\\n' \"$rel\" >> " + q + workspace + "/PREFIX-CHANGES.txt" + q + "\n");
    tools.git = write("git.sh", "export GIT_CONFIG_COUNT=4 GIT_CONFIG_KEY_0=core.hooksPath GIT_CONFIG_VALUE_0=/dev/null GIT_CONFIG_KEY_1=core.fsmonitor GIT_CONFIG_VALUE_1=false GIT_CONFIG_KEY_2=core.pager GIT_CONFIG_VALUE_2=cat GIT_CONFIG_KEY_3=diff.external GIT_CONFIG_VALUE_3=\n"
        "unset GIT_EXTERNAL_DIFF GIT_DIR GIT_WORK_TREE GIT_CONFIG_GLOBAL\n"
        "[ $# -ge 1 ] || { echo 'usage: git.sh init-worktree | status|diff|log|show|add|rm|mv|commit|ls-files|rev-parse|branch|restore ...' >&2; exit 2; }\n"
        "sub=$1; shift\n"
        "if [ \"$sub\" = init-worktree ]; then exec git -C " + q + clone + q + " worktree add -b fix/" + QFileInfo(workspace).fileName().left(8) + " " + q + workspace + "/darling" + q + "; fi\n"
        "for a in \"$@\"; do case \"$a\" in -c*|-C*|--git-dir*|--work-tree*|--exec-path*|--output*|--ext-diff|--textconv|--no-index|--upload-pack*|--receive-pack*|--open-files-in-pager*|--template*) echo \"refused option: $a\" >&2; exit 2;; esac; done\n"
        "case \"$sub\" in status|diff|log|show|add|rm|mv|commit|ls-files|rev-parse|branch|restore) ;; *) echo \"refused git subcommand: $sub\" >&2; exit 2;; esac\n"
        "cd " + q + workspace + "/darling" + q + " && exec git \"$sub\" \"$@\"\n");
    if (tools.error.isEmpty() && (tools.run.isEmpty() || tools.build.isEmpty() || tools.deploy.isEmpty() || tools.git.isEmpty())) tools.error = "Cannot prepare the agent tools.";
    return tools;
}
RecoveryChoices LauncherTroubleshooting::recoveryChoices() {
    QSettings settings("cristim", "darling-launcher");
    return {settings.value("recovery/import", false).toBool(), settings.value("recovery/report", false).toBool(), settings.value("recovery/ai", false).toBool(), settings.value("recovery/remember", false).toBool(), settings.value("recovery/agent").toString()};
}
void LauncherTroubleshooting::saveRecoveryChoices(const RecoveryChoices &choices) {
    QSettings settings("cristim", "darling-launcher");
    settings.setValue("recovery/import", choices.importLibrary); settings.setValue("recovery/report", choices.report);
    settings.setValue("recovery/ai", choices.ai); settings.setValue("recovery/remember", choices.remember); settings.setValue("recovery/agent", choices.agent);
}
LaunchChoicesDialog::LaunchChoicesDialog(const QString &app, bool mounted, QWidget *parent, bool failed) : QDialog(parent) {
    setObjectName("launchChoicesDialog"); setWindowTitle("Launch recovery choices");
    auto *layout = new QVBoxLayout(this);
    setProperty("failurePreferences", failed);
    auto *notice = new QLabel((failed ? app + " failed to launch. Choose recovery actions for this failure." : "Before launching " + app + ", choose what to do if a dependency is missing.") + " These choices are also available later in Settings."); notice->setWordWrap(true); notice->setTextFormat(Qt::PlainText); layout->addWidget(notice);
    copy = new QCheckBox("Import missing libraries from mounted macOS into this private prefix and retry"); copy->setObjectName("launchImportOption"); layout->addWidget(copy);
    mount = new QPushButton("Mount or select macOS source…"); mount->setObjectName("launchMountSource"); layout->addWidget(mount); connect(mount, &QPushButton::clicked, this, [this] { reject(); emit mountRequested(); });
    report = new QCheckBox("Prepare an issue draft using my GitHub account; ask before submitting the completed draft"); report->setObjectName("launchReportOption"); layout->addWidget(report);
    ai = new QCheckBox("Use AI in the background to implement missing functionality"); ai->setObjectName("launchAiOption"); layout->addWidget(ai);
    agent = new QComboBox; agent->setObjectName("launchAgent"); agent->addItems(LauncherTroubleshooting::fixAgents()); layout->addWidget(agent);
    const QString off = BackgroundFix::unavailable(); ai->setEnabled(off.isEmpty() && agent->count() > 0); ai->setToolTip(off);
    auto *sharing = new QLabel(!off.isEmpty() ? "Background fixing is off: " + off : QString("The agent runs in a sandbox and receives the loader output and local paths of the failure; you confirm the repository before each run. No Apple payloads are shared.")); sharing->setWordWrap(true); layout->addWidget(sharing);
    remember = new QCheckBox("Remember these choices for subsequent launches"); remember->setObjectName("rememberLaunchChoices"); layout->addWidget(remember);
    const auto saved = LauncherTroubleshooting::recoveryChoices(); copy->setChecked(saved.importLibrary); report->setChecked(saved.report); ai->setChecked(saved.ai && ai->isEnabled()); remember->setChecked(saved.remember);
    if (agent->findText(saved.agent) >= 0) agent->setCurrentText(saved.agent);
    setMounted(mounted);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel); layout->addWidget(buttons); connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept); connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}
RecoveryChoices LaunchChoicesDialog::choices() const { return {copy->isChecked(), report->isChecked(), ai->isChecked(), remember->isChecked(), agent->currentText()}; }
void LaunchChoicesDialog::setMounted(bool mounted) { setSourceAvailability(mounted, macOSPossible); }
void LaunchChoicesDialog::setSourceAvailability(bool mounted, bool possible) {
    macOSPossible = possible; copy->setVisible(mounted || !possible); copy->setEnabled(mounted);
    copy->setToolTip(possible ? QString() : "No APFS/HFS partition or usable macOS mount detected on this system.");
    mount->setVisible(!mounted && possible);
}
QString PipelineConsentDialog::isolationStatement(const QString &trace) {
    return "What is sent: a copy of the trace (names of unresolved imports and raw argument words recorded from your app, read from " + trace + ") "
        "goes to the research agent's service and may be kept in that tool's history. Later stages never receive it. Each later stage receives only "
        "the files the launcher copied to it after a text check: implementation gets the specification (and validation mismatch reports), never the trace or the research facts. "
        "If the specification asks for it, an optional reconciler reads Darling's source and sends implementation a fixed three-line answer.\n\n"
        "What stays on this computer: the run folder under " + PipelineWorkspace::defaultBase() + " keeps the trace copy, every agent's output log and an audit log until you delete it. "
        "When a run ends its folder is renamed and closed (mode 000). The audit log is hash-chained: it shows accidental damage and edits made during a run, "
        "but not a consistent rewrite by a program running as you; the chain head is saved read-only outside the run folder, which a program running as you could also replace.\n\n"
        "How the stages are separated: each stage has its own folder (mode 700); while an agent runs, the other folders and other runs are locked or unlistable, "
        "a fresh agent process starts for every stage, and agents get only a short list of environment variables (no tokens for other services, no SSH or desktop-bus sockets).\n\n"
        "This is not a sandbox. Not approved for Apple stock apps until a per-stage sandbox exists. Every stage runs as your user account, so the separation is not enforced against "
        "an agent that ignores its instructions: it can read any file your account can read and undo folder locks, and the launcher notices only some of that (detection, not prevention). "
        "A per-stage sandbox (namespaces or a separate account) is the planned follow-up. Between stages, while the launcher checks and copies files, the folders are not locked. "
        "Claude runs without your hooks, MCP servers and CLAUDE.md files and without shell or web tools, but its file tools are not confined by the operating system. "
        "Codex can read anywhere and write in its folder and temporary folders, with network access off. OpenCode is asked to deny shell, web and outside-folder access, "
        "which the launcher cannot verify. Codex and OpenCode keep their session history in your home folder. "
        "The launcher stops the processes an agent leaves behind that it can find; an agent can still start processes it cannot see, for example through systemd or a terminal multiplexer.";
}
PipelineConsentDialog::PipelineConsentDialog(const QString &tracePath, const QJsonObject &diagnostic, QWidget *parent)
    : QDialog(parent), trace(tracePath), symbol(diagnostic.value("missingSymbol").toString()), library(diagnostic.value("missingLibrary").toString()),
      fromStore(diagnostic.value("origin").toString() == "app-store") {
    setObjectName("pipelineConsentDialog"); setWindowTitle("Clean-room pipeline for " + symbol);
    auto *layout = new QVBoxLayout(this);
    auto *statement = new QLabel(isolationStatement(trace)); statement->setObjectName("pipelineIsolation"); statement->setWordWrap(true); statement->setTextFormat(Qt::PlainText); layout->addWidget(statement);
    const QStringList installed = LauncherTroubleshooting::agents(), defaults = MissingSymbolPipeline::defaultAgents(installed);
    for (int i = 0; i < HandoffStore::Stages.size(); ++i) {
        auto *combo = new QComboBox; combo->setObjectName("pipelineAgent-" + HandoffStore::Stages[i]); combo->addItems(installed);
        if (i < defaults.size()) combo->setCurrentText(defaults[i]);
        layout->addWidget(new QLabel(HandoffStore::Stages[i] + " agent:")); layout->addWidget(combo); stageAgents << combo;
    }
    auto *approve = new QCheckBox("I understand this is not a sandbox and approve sending each stage's inputs to the chosen agents"); approve->setObjectName("approvePipeline"); layout->addWidget(approve);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel); layout->addWidget(buttons);
    buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
    connect(approve, &QCheckBox::toggled, this, [buttons, installed](bool on) { buttons->button(QDialogButtonBox::Ok)->setEnabled(on && !installed.isEmpty()); });
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept); connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}
MissingSymbolPipeline::Options PipelineConsentDialog::options() const {
    MissingSymbolPipeline::Options o; o.trace = trace; o.symbol = symbol; o.library = library; o.fromStore = fromStore;
    for (auto *combo : stageAgents) o.agents << combo->currentText();
    return o;
}
void TroubleshootingDialog::chooseActions(bool copy, bool report, bool ai, const QString &selectedAgent) {
    if (auto *agents = findChild<QComboBox *>("agentChoices"))
        if (agents->findText(selectedAgent) >= 0) agents->setCurrentText(selectedAgent);
    if (!importOption) {
        if (report) reviewIssue();
        if (ai) requestBackgroundFix(selectedAgent);
        return;
    }
    importOption->setChecked(copy && importOption->isEnabled()); issueOption->setChecked(report); aiOption->setChecked(ai && aiOption->isEnabled());
    if (aiOption->isChecked()) findChild<QCheckBox *>("approveAgentData")->setChecked(true);
    applyingChoices = true;
    findChild<QPushButton *>("runDependencyActions")->click();
    applyingChoices = false;
}
TroubleshootingDialog::TroubleshootingDialog(const QJsonObject &initialData, QWidget *parent) : QDialog(parent), diagnostic(initialData) {
    setObjectName("troubleshootingDialog"); setWindowTitle("Troubleshoot app failure"); resize(780, 600);
    auto *layout = new QVBoxLayout(this);
    summary = new QLabel; summary->setObjectName("dependencySummary"); summary->setWordWrap(true); summary->setTextFormat(Qt::PlainText); layout->addWidget(summary);
    outcome = new QLabel; outcome->setObjectName("dependencyOutcome"); outcome->setWordWrap(true); outcome->setTextFormat(Qt::PlainText); layout->addWidget(outcome);
    const bool missing = !diagnostic.value("missingLibrary").toString().isEmpty();
    if (missing) {
        setWindowTitle("Missing dependency — " + diagnostic.value("app").toString());
        importOption = new QCheckBox("Import the missing library from my mounted macOS source and retry"); importOption->setObjectName("importDependencyOption"); layout->addWidget(importOption);
        mountSource = new QPushButton("Mount or select macOS source…"); mountSource->setObjectName("mountDependencySource"); layout->addWidget(mountSource); connect(mountSource, &QPushButton::clicked, this, &TroubleshootingDialog::mountRequested);
        issueOption = new QCheckBox("Report an issue — prepare the completed draft for review"); issueOption->setObjectName("reportIssueOption"); layout->addWidget(issueOption);
        aiOption = new QCheckBox("Use AI to implement the missing library or symbols in the background"); aiOption->setObjectName("aiFixOption"); layout->addWidget(aiOption);
        stopPrefix = new QPushButton("Stop processes in this prefix"); stopPrefix->setObjectName("stopDependencyPrefix"); layout->addWidget(stopPrefix); connect(stopPrefix, &QPushButton::clicked, this, &TroubleshootingDialog::stopRequested);
    }
    auto *choices = new QLabel("Local workaround: import the exact missing library into this private prefix and retry from the launcher.\nIssue draft: save reproduction steps and dependency provenance for your review; saving does not submit it.\nSource fix: start an installed agent in a separate workspace using the troubleshooting data shown below."); choices->setObjectName("contributionChoices"); choices->setWordWrap(true); layout->addWidget(choices);
    auto *saveIssue = new QPushButton("Save local issue draft…"); saveIssue->setObjectName("saveFailureIssue"); layout->addWidget(saveIssue);
    connect(saveIssue, &QPushButton::clicked, this, [this] {
        const QString file = QFileDialog::getSaveFileName(this, "Save proposed issue", "proposed-darling-issue.md", "Markdown (*.md)");
        if (file.isEmpty()) return;
        QSaveFile output(file);
        const AppEntry app{diagnostic.value("app").toString(), diagnostic.value("bundle").toString(), diagnostic.value("executable").toString(), diagnostic.value("sourceBundle").toString()};
        const QString body = LauncherCore::issueDraft(app, diagnostic.value("dependencyChain").toArray(), diagnostic.value("loaderOutput").toString(), diagnostic.value("sourceVolume").toString(), diagnostic.value("prefix").toString(), diagnostic.value("launcher").toString(), diagnostic.value("runtime").toString());
        if (!output.open(QIODevice::WriteOnly) || output.write(body.toUtf8()) < 0 || !output.commit()) QMessageBox::warning(this, "Issue draft", "Cannot save the local draft.");
    });
    auto *notice = new QLabel("Choose an installed agent for a separate clean-room source fix. Starting it shares loader output and local path provenance with that tool’s configured service. No Apple payloads are included. Work stays in a new workspace; no issue, push or PR is automatic."); notice->setWordWrap(true); layout->addWidget(notice);
    details = new QTextEdit; details->setReadOnly(true); details->setObjectName("troubleshootingData"); details->setPlainText(QString::fromUtf8(QJsonDocument(diagnostic).toJson())); layout->addWidget(details);
    auto *toggleDetails = new QPushButton("Show details"); toggleDetails->setObjectName("showDependencyDetails"); toggleDetails->setCheckable(true); layout->insertWidget(layout->indexOf(details), toggleDetails); details->hide();
    connect(toggleDetails, &QPushButton::toggled, this, [this, toggleDetails](bool shown) { details->setVisible(shown); toggleDetails->setText(shown ? "Hide details" : "Show details"); });
    auto *agentPanel = new QGroupBox("Clean-room source fix"); auto *agentLayout = new QVBoxLayout(agentPanel); layout->addWidget(agentPanel);
    auto *agents = new QComboBox; agents->setObjectName("agentChoices"); agents->addItems(LauncherTroubleshooting::fixAgents()); agentLayout->addWidget(agents);
    auto *workspace = new QLineEdit(LauncherDiscovery::dataRoot() + "/source-fixes/" + QUuid::createUuid().toString(QUuid::WithoutBraces)); workspace->setObjectName("agentWorkspace"); workspace->setParent(agentPanel); workspace->hide();
    auto *consent = new QCheckBox("I approve sharing the displayed troubleshooting data with the selected agent’s configured service."); consent->setObjectName("approveAgentData"); agentLayout->addWidget(consent);
    const QString off = BackgroundFix::unavailable();
    auto *background = new QCheckBox("Run in the background in a sandbox"); background->setObjectName("backgroundAgent"); background->setEnabled(off.isEmpty()); background->setToolTip(off); agentLayout->addWidget(background);
    if (!off.isEmpty()) { auto *reason = new QLabel("Background fixing is off: " + off); reason->setObjectName("backgroundOffReason"); reason->setWordWrap(true); reason->setTextFormat(Qt::PlainText); agentLayout->addWidget(reason); }
    auto *start = new QPushButton("Start selected agent"); start->setObjectName("startFixAgent"); start->setEnabled(false);
    auto updateStart = [=] { start->setEnabled(consent->isChecked() && agents->count() > 0 && (background->isChecked() || !QStandardPaths::findExecutable("xdg-terminal-exec").isEmpty())); };
    for (auto *option : {consent, background}) connect(option, &QCheckBox::toggled, this, updateStart);
    agentLayout->addWidget(start);
    auto *pipelineStart = new QPushButton("Clean-room pipeline from a missing-symbol trace…"); pipelineStart->setObjectName("startCleanRoomPipeline"); pipelineStart->setEnabled(!LauncherTroubleshooting::agents().isEmpty()); agentLayout->addWidget(pipelineStart);
    auto choosePipeline = [this](const QJsonObject diagnostic) {
        const QString trace = QFileDialog::getOpenFileName(this, "Choose the missing-symbol trace", {}, "Trace (*.jsonl);;All files (*)");
        if (trace.isEmpty()) return;
        PipelineConsentDialog consent(trace, diagnostic, this);
        if (consent.exec() != QDialog::Accepted) return;
        static bool recovered = false; // runs left locked by a crash; only safe before this process starts any run
        if (!recovered) { recovered = true; PipelineWorkspace::recover(PipelineWorkspace::defaultBase()); }
        QString error; const auto workspace = PipelineWorkspace::create(PipelineWorkspace::defaultBase(), &error);
        if (!workspace.valid()) { status->setText("Cannot create the pipeline folders: " + error); return; }
        QWidget *window = parentWidget() ? parentWidget() : this;
        auto *pipeline = new MissingSymbolPipeline(workspace, consent.options(), window);
        connect(pipeline, &MissingSymbolPipeline::statusChanged, this, [this](const QString &message) { status->setText(message); });
        if (auto *main = qobject_cast<QMainWindow *>(window)) connect(pipeline, &MissingSymbolPipeline::statusChanged, main, [main](const QString &message) { main->statusBar()->showMessage(message); });
        connect(pipeline, &MissingSymbolPipeline::complianceReport, window, [window, root = workspace.root](const QString &stage, const QStringList &rules) {
            auto *box = new QMessageBox(QMessageBox::Warning, "Report to compliance", "The " + stage + " stage produced text matching rule " + rules.join(", ") + " (possible exposure to Apple machine code). The status line says what happened to the stage and the run.\n\nReport this run to coord-compliance: " + root, QMessageBox::Ok, window);
            box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose); box->open();
        });
        connect(pipeline, &MissingSymbolPipeline::finished, pipeline, &QObject::deleteLater);
        pipeline->start();
    };
    connect(pipelineStart, &QPushButton::clicked, this, [=] { searchExistingPrs(diagnostic, [=, data = diagnostic] { choosePipeline(data); }); });
    status = new QLabel; status->setObjectName("troubleshootingStatus"); status->setWordWrap(true); status->setTextFormat(Qt::PlainText); layout->addWidget(status);
    // Takes the diagnostic of the click: it may change while existing PRs are being searched.
    auto launch = [=](const QJsonObject diagnostic) {
        QString directory = QDir::cleanPath(workspace->text());
        QString parent = QFileInfo(directory).absolutePath(); QString suffix = QFileInfo(directory).fileName();
        while (!QFileInfo::exists(parent) && parent != "/") { suffix = QFileInfo(parent).fileName() + '/' + suffix; parent = QFileInfo(parent).absolutePath(); }
        const QString resolved = QFileInfo(parent).canonicalFilePath() + '/' + suffix;
        if (!QDir::isAbsolutePath(directory) || directory == "/" || QFileInfo::exists(directory) || QFileInfo(directory).isSymLink()) { status->setText("Choose a new absolute workspace directory."); return; }
        for (const QString &field : {"prefix", "sourceVolume"}) {
            QString confined = QFileInfo(diagnostic.value(field).toString()).canonicalFilePath();
            if (!confined.isEmpty() && (directory == confined || directory.startsWith(confined + '/') || resolved == confined || resolved.startsWith(confined + '/'))) { status->setText("Workspace must be outside prefixes and the mounted macOS volume."); return; }
        }
        if (!QDir().mkpath(directory)) { status->setText("Cannot create source-fix workspace."); return; }
        const QString canonical = QFileInfo(directory).canonicalFilePath();
        for (const QString &field : {"prefix", "sourceVolume"}) {
            QString confined = QFileInfo(diagnostic.value(field).toString()).canonicalFilePath();
            if (!confined.isEmpty() && (canonical == confined || canonical.startsWith(confined + '/'))) { status->setText("Workspace parent resolves inside a prefix or source volume."); return; }
        }
        QSaveFile report(directory + "/TROUBLESHOOTING.json");
        if (!report.open(QIODevice::WriteOnly) || report.write(QJsonDocument(diagnostic).toJson()) < 0 || !report.commit()) { status->setText("Cannot save diagnostic report."); return; }
        const QString prefixPath = diagnostic.value("prefix").toString(), runtimePath = diagnostic.value("runtime").toString(), launcherPath = diagnostic.value("launcher").toString(), bundlePath = diagnostic.value("bundle").toString(), executableName = diagnostic.value("executable").toString();
        const QString clone = LauncherDiscovery::dataRoot() + "/sources/vibedarling";
        const auto agentTools = LauncherTroubleshooting::prepareAgentTools(diagnostic, directory, clone);
        if (!agentTools.valid()) { status->setText(agentTools.error); return; }
        const QString instructions = "Use TROUBLESHOOTING.json (exit status, signal and loader output of the failed launch) to investigate and fix this Darling app failure. "
            "WORK IN THE IMPORTED PREFIX: the prefix is " + prefixPath + " and the failing app is /" + bundlePath + ". Reproduce the failure exactly as the launcher runs it with `" + agentTools.run + "` (it sets the prefix and runtime and applies a 60 second timeout). "
            "Fix it in place as far as you can WITHOUT IMPACTING OTHER APPS: prefer changes scoped to this app (app-local libraries, per-app environment); if a shared file in the prefix must change, first back up the original under " + prefixPath + "/.darling-launcher/backups/ keeping its relative path, and list every changed prefix path in " + directory + "/PREFIX-CHANGES.txt so it can be reverted. Never change /usr/local, the system runtime, other prefixes or other imported apps. "
            "THE SOURCE IS ALREADY CLONED at " + clone + ". Do not clone it again and do not modify that checkout directly: create your own git worktree on it with `" + agentTools.git + " init-worktree` and make and commit your source changes there with `" + agentTools.git + " <status|diff|log|show|add|rm|mv|commit|branch|restore> ...` (it works inside " + directory + "/darling only). Read its AGENTS.md. Configure and build with `" + agentTools.build + " configure` and `" + agentTools.build + " build` (it builds in " + directory + "/build under the shared heavy-build lock) and deploy built files back into the prefix one at a time with `" + agentTools.deploy + " <file inside the workspace> <relative path inside the prefix>`, which backs up the original and records the change. These four scripts are the only commands you may run. "
            "Work only from source, published APIs, headers, interface metadata, loader output and process exit status. Never disassemble, decompile, inspect machine code, dump Apple symbols or commit Apple apps/libraries; `coredumpctl info` module names are fine but do not open core dumps in a debugger. Do not inspect dyld cache implementation bytes. Do not unlock or change encrypted volumes. "
            "Add meaningful tests, commit your change locally, and do not push or submit any issue or PR. If a fix cannot be specified without binary inspection, explain the blocker. "
            "The launcher does not verify or publish a fix for now, so report plainly what you changed, what you ran and what is still unproven."
            + (diagnostic.value("origin").toString() == "app-store" ? QString(" ") + kStoreAppRule : QString());
        QSaveFile prompt(directory + "/FIX-INSTRUCTIONS.txt");
        if (!prompt.open(QIODevice::WriteOnly) || prompt.write(instructions.toUtf8()) < 0 || !prompt.commit()) { status->setText("Cannot save agent instructions."); return; }
        const QString chosen = agents->currentText(), executable = QStandardPaths::findExecutable(chosen);
        const auto arguments = LauncherTroubleshooting::agentArguments(chosen, instructions);
        if (executable.isEmpty() || arguments.isEmpty()) { status->setText("Selected agent is no longer installed."); return; }
        const bool launched = QProcess::startDetached(QStandardPaths::findExecutable("xdg-terminal-exec"), QStringList{"--dir=" + directory, "--", executable} + arguments, directory);
        status->setText(launched ? "Agent started in " + directory + ". Review what it changed; the launcher does not verify or publish it." : "Could not open the selected agent in a terminal.");
    };
    connect(start, &QPushButton::clicked, this, [=] {
        if (!consent->isChecked()) return;
        if (background->isChecked()) requestBackgroundFix(agents->currentText());
        else if (agents->currentText() == "agy") status->setText("agy can only run in the background here.");
        else searchExistingPrs(diagnostic, [=, data = diagnostic] { launch(data); });
    });
    if (missing) {
        saveIssue->hide(); choices->hide();
        aiOption->setEnabled(off.isEmpty() && agents->count() > 0); aiOption->setToolTip(off);
        auto *apply = new QPushButton("Run selected actions"); apply->setObjectName("runDependencyActions"); apply->setEnabled(false); layout->addWidget(apply);
        auto updateActions = [=] { apply->setEnabled((importOption->isChecked() || issueOption->isChecked() || aiOption->isChecked()) && (!aiOption->isChecked() || consent->isChecked())); };
        for (auto *option : {importOption, issueOption, aiOption, consent}) connect(option, &QCheckBox::toggled, this, updateActions);
        connect(apply, &QPushButton::clicked, this, [=] {
            const bool copy = importOption->isChecked(), report = issueOption->isChecked(), fix = aiOption->isChecked();
            if (!applyingChoices) emit actionsChosen(copy, report, fix, agents->currentText());
            if (copy) emit importRequested();
            if (report) reviewIssue();
            if (fix) requestBackgroundFix(agents->currentText());
            importOption->setChecked(false); issueOption->setChecked(false); aiOption->setChecked(false);
        });
    }
    updateDiagnostic(diagnostic, false, false);
    gh = QStandardPaths::findExecutable("gh");
    if (gh.isEmpty()) status->setText("GitHub CLI is not installed. Agent work and local drafts are available.");
    else {
        auto *check = new QProcess(this);
        connect(check, &QProcess::finished, this, [this, check](int code, QProcess::ExitStatus exit) { authenticated = code == 0 && exit == QProcess::NormalExit; setProperty("authenticated", authenticated); for (auto *button : findChildren<QPushButton *>("approveCompletedIssue")) button->setEnabled(authenticated && !button->parent()->property("draftStale").toBool() && !button->parent()->property("submitted").toBool()); status->setText(authenticated ? "GitHub CLI authenticated. Completed issue drafts can be reviewed and explicitly approved here." : "GitHub CLI is not authenticated. Sign in separately before submitting a reviewed issue."); check->deleteLater(); });
        connect(check, &QProcess::errorOccurred, this, [this, check](QProcess::ProcessError error) { if (error == QProcess::FailedToStart) { status->setText("Cannot start GitHub CLI authentication check."); check->deleteLater(); } });
        QTimer::singleShot(15000, check, [this, check] { if (check->state() != QProcess::NotRunning) { status->setText("GitHub CLI authentication check timed out."); check->kill(); } });
        check->start(gh, {"auth", "status", "--hostname", "github.com"});
    }
    auto *close = new QPushButton("Later"); layout->addWidget(close); connect(close, &QPushButton::clicked, this, &QDialog::reject);
}
TroubleshootingDialog::~TroubleshootingDialog() {
    for (auto *process : findChildren<QProcess *>()) process->disconnect();
}
void TroubleshootingDialog::done(int result) {
    for (auto *dialog : findChildren<QDialog *>("issueApprovalDialog"))
        for (auto *process : dialog->findChildren<QProcess *>()) if (process->state() != QProcess::NotRunning) { status->setText("Wait for the approved issue submission to finish before closing."); return; }
    // Questions left open are dropped, not declined.
    for (auto *box : findChildren<QDialog *>())
        if (box->objectName() == "fixConfirmDialog" || box->objectName() == "existingPrDialog") delete box;
    const auto dropped = std::exchange(fixes, {});
    asking = false;
    closed = true;
    for (const auto &library : std::exchange(refused, {}) + std::exchange(checking, {}).values()) emit fixDropped(library);
    for (const auto &fix : dropped) emit fixDropped(fix.data.value("missingLibrary").toString());
    QDialog::done(result);
}
void TroubleshootingDialog::updateDiagnostic(const QJsonObject &data, bool canImport, bool launchRunning, const QString &result) {
    if (diagnostic != data) if (auto *consent = findChild<QCheckBox *>("approveAgentData")) consent->setChecked(false);
    diagnostic = data;
    updateIssueDrafts();
    details->setPlainText(QString::fromUtf8(QJsonDocument(data).toJson()));
    const QString symbol = data.value("missingSymbol").toString(), library = data.value("missingLibrary").toString();
    summary->setText(library.isEmpty() ? data.value("app").toString() + " troubleshooting" : data.value("app").toString() + " needs " + library + (symbol.isEmpty() ? QString() : "\nUnresolved symbol: " + symbol));
    outcome->setText(result);
    const bool mounted = data.value("sourceMounted").toBool();
    const bool possible = data.value("sourceAvailable").toBool(true);
    if (mountSource) mountSource->setVisible(!mounted && possible);
    if (importOption) { importOption->setVisible(mounted || !possible); importOption->setEnabled(canImport && mounted); if (!canImport || !mounted) importOption->setChecked(false); importOption->setToolTip(!possible ? "No APFS/HFS partition or usable macOS mount detected on this system." : launchRunning ? "Stop the stalled launch process explicitly before importing and retrying. This affects all apps in this prefix." : "Import the exact standalone library from the displayed macOS source into the displayed private prefix."); }
    if (stopPrefix) stopPrefix->setVisible(launchRunning);
}
QString TroubleshootingDialog::issueBody() const {
    const AppEntry app{diagnostic.value("app").toString(), diagnostic.value("bundle").toString(), diagnostic.value("executable").toString(), diagnostic.value("sourceBundle").toString()};
    return LauncherCore::issueDraft(app, diagnostic.value("dependencyChain").toArray(), diagnostic.value("loaderOutput").toString(), diagnostic.value("sourceVolume").toString(), diagnostic.value("prefix").toString(), diagnostic.value("launcher").toString(), diagnostic.value("runtime").toString());
}
void TroubleshootingDialog::updateIssueDrafts() {
    const QString latest = issueBody();
    for (auto *dialog : findChildren<QDialog *>("issueApprovalDialog")) {
        if (dialog->property("submitted").toBool()) continue;
        auto *body = dialog->findChild<QTextEdit *>("issueBody");
        if (dialog->property("latestBody").toString() == latest) continue;
        dialog->setProperty("latestBody", latest);
        if (!body->document()->isModified()) body->setPlainText(latest);
        else {
            dialog->findChild<QLabel *>("issueSubmissionStatus")->setText("Dependency chain changed. Your edits were preserved; use Refresh draft to review the latest provenance before submitting.");
            dialog->setProperty("draftStale", true); dialog->findChild<QPushButton *>("refreshIssueDraft")->show(); dialog->findChild<QPushButton *>("approveCompletedIssue")->setEnabled(false);
        }
    }
}
void TroubleshootingDialog::reviewIssue() {
    auto *dialog = new IssueApprovalDialog(this); dialog->setObjectName("issueApprovalDialog"); dialog->setWindowTitle("Review completed issue draft"); dialog->setAttribute(Qt::WA_DeleteOnClose); dialog->resize(820, 650);
    auto *layout = new QVBoxLayout(dialog);
    auto *notice = new QLabel("Review the complete draft and redact local paths. Selecting Report prepares this draft and searches existing issues and PRs for the file and symbol; only approving this completed draft submits it."); notice->setWordWrap(true); layout->addWidget(notice);
    auto *repo = new QLineEdit("darlinghq/darling"); repo->setObjectName("issueRepository"); repo->setReadOnly(true); layout->addWidget(repo);
    auto *title = new QLineEdit(diagnostic.value("app").toString() + " missing loader dependency"); title->setObjectName("issueTitle"); layout->addWidget(title);
    auto *body = new QTextEdit; body->setObjectName("issueBody"); body->setPlainText(issueBody()); layout->addWidget(body); dialog->setProperty("latestBody", issueBody());
    auto *result = new QLabel; result->setObjectName("issueSubmissionStatus"); result->setWordWrap(true); layout->addWidget(result);
    auto *save = new QPushButton("Save local draft…"); layout->addWidget(save);
    connect(save, &QPushButton::clicked, dialog, [=] { const auto file = QFileDialog::getSaveFileName(dialog, "Save reviewed issue", "proposed-issue.md", "Markdown (*.md)"); if (file.isEmpty()) return; QSaveFile output(file); if (!output.open(QIODevice::WriteOnly) || output.write(body->toPlainText().toUtf8()) < 0 || !output.commit()) result->setText("Cannot save local draft."); else result->setText("Draft saved locally. Nothing submitted."); });
    auto *approve = new QPushButton("Approve completed issue and submit"); approve->setObjectName("approveCompletedIssue"); approve->setEnabled(authenticated); layout->addWidget(approve);
    auto *refresh = new QPushButton("Refresh draft with latest dependency chain (replaces edits)"); refresh->setObjectName("refreshIssueDraft"); layout->addWidget(refresh); refresh->hide();
    auto searchDraft = [this, dialog, layout] {
        const QStringList terms = PrSearch::terms(diagnostic.value("missingSymbol").toString(), {diagnostic.value("missingLibrary").toString()});
        delete dialog->findChild<QTextBrowser *>("existingPrs");
        if (terms.isEmpty()) { addExistingPrs(layout, {}); return; }
        dialog->setProperty("searching", true);
        auto *watcher = new QFutureWatcher<PrSearch::Result>(dialog);
        connect(watcher, &QFutureWatcher<PrSearch::Result>::finished, dialog, [dialog, layout, watcher] {
            dialog->setProperty("searching", false); addExistingPrs(layout, watcher->result()); watcher->deleteLater();
        });
        watcher->setFuture(QtConcurrent::run([terms] { return PrSearch::search({}, terms); }));
    };
    searchDraft();
    connect(refresh, &QPushButton::clicked, dialog, [=] { searchDraft(); body->setPlainText(issueBody()); dialog->setProperty("latestBody", issueBody()); dialog->setProperty("draftStale", false); refresh->hide(); approve->setEnabled(authenticated); result->setText("Latest dependency chain loaded. Review and redact this completed draft before approval."); });
    if (!authenticated) result->setText("GitHub CLI is not authenticated. You can save the draft locally.");
    connect(approve, &QPushButton::clicked, dialog, [=] {
        if (!authenticated || dialog->property("draftStale").toBool()) return;
        if (title->text().trimmed().isEmpty() || body->toPlainText().trimmed().isEmpty()) { result->setText("Complete the title and body for darlinghq/darling."); return; }
        const QString found = PrSubmission::personalData(title->text() + '\n' + body->toPlainText());
        if (!found.isEmpty()) { result->setText("Not sent: the issue contains " + found + ". Remove it and approve again."); return; }
        if (dialog->property("searching").toBool()) { result->setText("Still searching existing issues and PRs. Approve again when the list appears."); return; }
        auto *file = new QTemporaryFile(dialog); if (!file->open() || file->write(body->toPlainText().toUtf8()) < 0 || !file->flush()) { result->setText("Cannot prepare approved draft."); return; }
        auto *submit = new QProcess(dialog); dialog->setProperty("submitted", true); approve->setEnabled(false); result->setText("Submitting approved issue…");
        connect(submit, &QProcess::finished, dialog, [=](int code, QProcess::ExitStatus exit) { result->setText(code == 0 && exit == QProcess::NormalExit ? "Issue submitted: " + QString::fromUtf8(submit->readAllStandardOutput()).trimmed() : "Issue submission failed: " + QString::fromUtf8(submit->readAllStandardError()).trimmed()); submit->deleteLater(); file->deleteLater(); });
        connect(submit, &QProcess::errorOccurred, dialog, [=](QProcess::ProcessError error) { if (error == QProcess::FailedToStart) { result->setText("Cannot start GitHub CLI. No issue submitted."); submit->deleteLater(); file->deleteLater(); } });
        submit->start(gh, {"issue", "create", "--repo", "darlinghq/darling", "--title", title->text(), "--body-file", file->fileName()});
    });
    auto *close = new QPushButton("Close"); layout->addWidget(close); connect(close, &QPushButton::clicked, dialog, &QDialog::reject); dialog->show();
}
void TroubleshootingDialog::searchExistingPrs(const QJsonObject &data, const std::function<void()> &then, const std::function<void()> &declined) {
    if (searching) return;
    const QStringList terms = PrSearch::terms(data.value("missingSymbol").toString(), {data.value("missingLibrary").toString()});
    if (terms.isEmpty()) { then(); status->setText(PrSearch::Result{}.summary() + '\n' + status->text()); return; }
    searching = true; status->setText("Searching existing issues and PRs…");
    auto *watcher = new QFutureWatcher<PrSearch::Result>(this);
    connect(watcher, &QFutureWatcher<PrSearch::Result>::finished, this, [this, watcher, then, declined] {
        const auto result = watcher->result(); watcher->deleteLater(); searching = false;
        if (closed) return; // an answer already queued when the popup closed starts nothing
        status->setText(result.summary());
        if (result.error.isEmpty() && result.found.isEmpty()) { then(); return; }
        auto *box = new QDialog(this); box->setObjectName("existingPrDialog"); box->setWindowTitle("Existing issues and pull requests"); box->setAttribute(Qt::WA_DeleteOnClose); box->resize(700, 260);
        auto *layout = new QVBoxLayout(box); addExistingPrs(layout, result);
        auto *go = new QPushButton("Start a new fix anyway"); go->setObjectName("startDespiteExistingPr"); layout->addWidget(go);
        auto *stop = new QPushButton("Do not start"); stop->setObjectName("keepExistingPr"); layout->addWidget(stop);
        connect(go, &QPushButton::clicked, box, [box, then] { box->accept(); then(); });
        connect(stop, &QPushButton::clicked, box, &QDialog::reject);
        if (declined) connect(box, &QDialog::rejected, this, declined);
        box->open();
    });
    watcher->setFuture(QtConcurrent::run([terms] { return PrSearch::search({}, terms); }));
}
void TroubleshootingDialog::showStatus(const QString &message) {
    status->setText(message);
    if (auto *window = qobject_cast<QMainWindow *>(parentWidget())) window->statusBar()->showMessage(message);
}
void TroubleshootingDialog::requestBackgroundFix(const QString &agent) {
    const QString library = diagnostic.value("missingLibrary").toString(), key = failureKey(diagnostic);
    QObject *owner = parentWidget() ? static_cast<QObject *>(parentWidget()) : this;
    for (auto *job : owner->findChildren<BackgroundFix *>())
        if (job->isRunning() && job->property("failure").toString() == key) return showStatus("A fix for this failure is already running.");
    bool waiting = checking.contains(key);
    for (const auto &fix : std::as_const(fixes)) waiting = waiting || failureKey(fix.data) == key;
    if (waiting) return showStatus("A fix for this failure is already waiting for your answer.");
    checking.insert(key, library);
    showStatus("Checking the login…");
    // The checks start programs and may take seconds.
    struct Check { QString why; bool memoryLimit = false; };
    auto *watcher = new QFutureWatcher<Check>(this);
    connect(watcher, &QFutureWatcher<Check>::finished, this, [this, watcher, agent, library, key, data = diagnostic] {
        const Check check = watcher->result(); watcher->deleteLater();
        if (closed) return; // done() has reported it
        checking.remove(key);
        if (!check.why.isEmpty()) { refused << library; return showStatus(check.why); }
        fixes.append({agent, data, check.memoryLimit});
        askNextFix();
    });
    watcher->setFuture(QtConcurrent::run([agent] {
        Check check;
        check.why = BackgroundFix::unavailable();
        if (!check.why.isEmpty()) check.why = "Background fixing is off: " + check.why;
        else if ((check.why = AgentRun::precheck(agent)).isEmpty()) check.memoryLimit = AgentRun::memoryLimitAvailable();
        return check;
    }));
}
void TroubleshootingDialog::fixSettled() {
    if (!fixes.isEmpty()) fixes.removeFirst();
    asking = false;
    askNextFix();
}
void TroubleshootingDialog::askNextFix() {
    if (fixes.isEmpty()) return;
    if (asking) return showStatus("The fix for " + fixes.last().data.value("missingLibrary").toString() + " waits until you answer the open question.");
    asking = true;
    const QString agent = fixes.first().agent;
    const QJsonObject data = fixes.first().data;
    const QString library = data.value("missingLibrary").toString(), key = failureKey(data);
    QWidget *owner = parentWidget() ? parentWidget() : this;
    auto *box = new QDialog(this); box->setObjectName("fixConfirmDialog"); box->setWindowTitle("Start a sandboxed fix"); box->setAttribute(Qt::WA_DeleteOnClose); box->resize(720, 560);
    auto *layout = new QVBoxLayout(box);
    auto *notice = new QLabel(agent + " will work in a sandbox: it can write only a new folder holding a copy of the repository below, and reach only its model service. "
        "It receives exactly the instructions and troubleshooting data below, including local paths. Its patch is saved for you; it is not verified and no PR is offered. "
        "The run is stopped after " + QString::number(AgentRun::Limits{}.seconds / 60) + " minutes. The repository's submodules are not included."
        + (fixes.first().memoryLimit ? QString() : QString(" There is no memory limit: this session cannot set one."))
        + (library.isEmpty() ? QString() : " Missing library: " + library)); notice->setWordWrap(true); notice->setTextFormat(Qt::PlainText); layout->addWidget(notice);
    auto *repo = new QLineEdit(FixRun::proposedRepo(library)); repo->setObjectName("fixRepository"); layout->addWidget(new QLabel("Repository to fix:")); layout->addWidget(repo);
    auto *verifiable = new QLabel; verifiable->setObjectName("fixBase"); verifiable->setWordWrap(true); verifiable->setTextFormat(Qt::PlainText); layout->addWidget(verifiable);
    auto *shown = new QTextEdit; shown->setObjectName("fixData"); shown->setReadOnly(true); layout->addWidget(shown);
    auto *go = new QPushButton("Start the fix in this repository"); go->setObjectName("startSandboxedFix"); layout->addWidget(go);
    auto *stop = new QPushButton("Do not start"); stop->setObjectName("cancelSandboxedFix"); layout->addWidget(stop);
    // The tree is read once: the commit that is shown is the one the run starts from.
    const ComponentTree::Tree tree = ComponentTree::read(data.value("launcher").toString());
    const auto describe = [tree, data, go, verifiable, shown](const QString &name) {
        go->setEnabled(FixRun::validRepo(name));
        QString why;
        const QString base = tree.base(name, &why);
        const bool testable = BackgroundFix::Request{{}, name, data, base}.verifiable();
        if (!base.isEmpty() && !testable) why = "only a fix for a missing symbol can be verified.";
        verifiable->setText(!testable ? "The result cannot be verified: " + PrSubmission::visible(why)
            : "The source starts at the commit that " + tree.nightly + " was built from, so that the patch can be built and tested against that nightly.");
        shown->setPlainText(PrSubmission::visible("Instructions to the agent:\n" + BackgroundFix::instructions(name, testable, data.value("origin").toString() == "app-store")
            + "\n\nSource: " + name + " at " + (base.isEmpty() ? QString("the newest commit of its default branch") : "commit " + base)
            + "\n\nTROUBLESHOOTING.json:\n" + QString::fromUtf8(QJsonDocument(data).toJson())));
    };
    describe(repo->text());
    connect(repo, &QLineEdit::textChanged, go, describe);
    connect(stop, &QPushButton::clicked, box, &QDialog::reject);
    connect(box, &QDialog::rejected, this, &TroubleshootingDialog::fixSettled);
    connect(go, &QPushButton::clicked, box, [this, box, repo, agent, owner, key, data, tree] {
        if (searching) return showStatus("Still searching existing issues and PRs. Press Start again in a moment.");
        QString why;
        const BackgroundFix::Request request{agent, repo->text(), data, tree.base(repo->text(), &why)};
        box->accept();
        searchExistingPrs(request.diagnostic, [this, owner, key, request] {
            auto *job = new BackgroundFix(request, owner); job->setProperty("failure", key);
            connect(job, &BackgroundFix::statusChanged, this, [this](const QString &message) { status->setText(message); });
            if (auto *window = qobject_cast<QMainWindow *>(owner)) connect(job, &BackgroundFix::statusChanged, window, [window](const QString &message) { window->statusBar()->showMessage(message); });
            job->start();
            fixSettled();
        }, [this] { fixSettled(); });
    });
    box->open();
}
