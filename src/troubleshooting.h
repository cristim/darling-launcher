// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QDialog>
#include <QJsonObject>
#include <QStringList>
#include <QProcess>
#include "backgroundfix.h"
#include "prsubmit.h"
class QLabel;
class QPushButton;
class QCheckBox;
class QComboBox;
class QLineEdit;
class QTextEdit;
struct PrProposal {
    QJsonObject fields;
    QByteArray patch;
    QString commit, error;
    bool valid() const { return error.isEmpty() && !patch.isEmpty(); }
};
namespace LauncherTroubleshooting {
QStringList agents();
// The agents a sandboxed background fix can be asked of; opencode is listed so that the refusal can say why.
QStringList fixAgents();
QStringList agentArguments(const QString &agent, const QString &prompt);
struct AgentAccess { QStringList directories; QStringList tools; };
struct AgentTools { QString directory, run, build, deploy, git, error; bool valid() const { return error.isEmpty(); } };
AgentTools prepareAgentTools(const QJsonObject &diagnostic, const QString &workspace, const QString &clone);
QStringList backgroundArguments(const QString &agent, const QString &prompt, const AgentAccess &access = {});
PrProposal reviewProposal(const QString &file);
}
struct RecoveryChoices {
    bool importLibrary = false, report = false, ai = false, remember = false;
    QString agent;
};
class LaunchChoicesDialog : public QDialog {
    Q_OBJECT
public:
    LaunchChoicesDialog(const QString &app, bool mounted, QWidget *parent = nullptr, bool failed = false);
    RecoveryChoices choices() const;
    void setMounted(bool mounted);
    void setSourceAvailability(bool mounted, bool possible);
signals:
    void mountRequested();
private:
    QCheckBox *copy, *report, *ai, *remember;
    QComboBox *agent;
    QPushButton *mount;
    bool macOSPossible = true;
};
namespace LauncherTroubleshooting {
RecoveryChoices recoveryChoices();
void saveRecoveryChoices(const RecoveryChoices &choices);
}
#include "pipeline.h"
// Consent for the missing-symbol clean-room pipeline, stating plainly how far the stages are isolated.
class PipelineConsentDialog : public QDialog {
    Q_OBJECT
public:
    PipelineConsentDialog(const QString &trace, const QString &symbol, const QString &library, QWidget *parent = nullptr);
    static QString isolationStatement(const QString &trace);
    MissingSymbolPipeline::Options options() const;
private:
    QList<QComboBox *> stageAgents;
    QString trace, symbol, library;
};
class TroubleshootingDialog : public QDialog {
    Q_OBJECT
public:
    explicit TroubleshootingDialog(const QJsonObject &diagnostic, QWidget *parent = nullptr);
    ~TroubleshootingDialog() override;
public slots:
    void done(int result) override;
    void loadProposal(const QString &file);
    void reviewIssue();
    void chooseActions(bool importLibrary, bool report, bool ai, const QString &agent);
    void updateDiagnostic(const QJsonObject &data, bool canImport, bool launchRunning, const QString &result = {});
signals:
    void actionsChosen(bool copy, bool report, bool ai, const QString &agent);
    void importRequested();
    void mountRequested();
    void stopRequested();
private:
    // Asks the user to confirm the repository, searches it, then starts a sandboxed run.
    void requestBackgroundFix(const QString &agent);
    void showStatus(const QString &message);
    // Runs then() at once when nothing was found, else after the user chose to start anyway.
    void searchExistingPrs(const std::function<void()> &then);
    bool searching = false;
    QString issueBody() const;
    void updateIssueDrafts();
    bool applyingChoices = false;
    QJsonObject diagnostic;
    QCheckBox *importOption = nullptr, *issueOption = nullptr, *aiOption = nullptr;
    QTextEdit *details;
    QLabel *summary, *outcome;
    QPushButton *stopPrefix = nullptr, *mountSource = nullptr;
    QString gh;
    bool authenticated = false;
    QLabel *status;
    QPushButton *review;
};
