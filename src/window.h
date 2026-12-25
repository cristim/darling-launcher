// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core.h"
#include "frameworkresources.h"
#include "sources.h"
#include "troubleshooting.h"
#include <functional>
#include <QJsonArray>
#include <QMainWindow>
#include <QMap>
#include <QProcess>
#include <QSet>
#include <QPointer>

class QComboBox;
class QCloseEvent;
class QLabel;
class QWidget;
class QLineEdit;
class QListWidget;
class QPushButton;
class QTextEdit;
class QProgressBar;
class MountDialog;
class AppBrowser;
class AppStoreDialog;
struct StoreOptions;
class ImportedBrowser;
class QDialog;
class QSplitter;
class PrefixDialog;
class PrefixInit;
class TroubleshootingDialog;

class Window : public QMainWindow {
public:
    explicit Window(const QString &builderScript = {}, bool mountAll = false, std::function<QList<SourceMount>()> mountProvider = LauncherSources::mounts);
    ~Window() override;
    void offerRuntimeSetup();
    std::function<void()> detectRuntime;
    std::function<void(StoreOptions &)> appStoreOptions; // for tests: a fake tool and store
protected:
    void closeEvent(QCloseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
private:
    std::function<QList<SourceMount>()> mountProvider;
    QComboBox *sourceChoices;
    QLabel *sourceSummary;
    QString sourceSignature;
    bool sourceChoicesInitialized = false;
    QString prefixBuilderScript;
    void runPrefixMaintenance(bool repair);
    bool waitForPrefixCheck(); // true, with a status message, while Verify or Repair runs
    void openRuntimeBuilder(bool fresh = false, bool automatic = false);
    void offerExistingDarling();
    void importQueued();
    void notifyDesktop(const QString &title, const QString &body);
    void showQueuedImports();
    QStringList queuedImports;
    QString hoverKey;
    QHash<QString, QJsonObject> exitInfo;
    QWidget *setupBanner = nullptr;
    QLabel *setupStatus = nullptr;
    QLineEdit *volume;
    QLineEdit *prefix;
    QLineEdit *darling;
    QLineEdit *runtimeRoot;
    AppBrowser *available;
    QLabel *sourceEmpty;
    QLabel *importedEmpty;
    ImportedBrowser *apps;
    QDialog *settingsDialog;
    QSplitter *browserSplitter;
    QComboBox *prefixChoices;
    void updatePrefixChoices();
    QComboBox *runtimeChoices = nullptr;
    void updateRuntimeChoices();
    void selectRuntime(const QString &launcher, const QString &installRoot);
    bool showPrefixUpdate(const QString &launcher, const QString &path);
    void startPrefixInit(const QString &launcher, const QString &installRoot, const QString &path, std::function<void()> ready);
    QPointer<PrefixInit> prefixInit;
    QSet<QString> failedApps;
    QList<LauncherCore::TrashReceipt> trashedApps;
    QLabel *trashNotice;
    QPushButton *undoTrash;
    QMap<QString, QPointer<TroubleshootingDialog>> recoveryDialogs;
    QPushButton *troubleshoot = nullptr;
    QMap<QString, RecoveryChoices> launchChoices;
    QMap<QString, QString> recoveryOutcomes;
    QMap<QString, QSet<QString>> recoveryActions;
    void dispatchRecovery(const QString &key);
    bool confirmLaunch(const QString &key, bool failed = false);
    void recoverFailure(const QString &key);
    QSet<QString> failurePreferencesShown, recoveryReady;
    bool hasMountedSource() const;
    bool hasPossibleMacOSSource() const;
    void discoverMacPartitions();
    QProcess *partitionDiscovery = nullptr;
    bool macPartitionsPossible = true;
    QJsonObject diagnostic(const QString &key) const;
    void showRecovery(const QString &key);
    void closeRecovery(const QString &key);
    void updateRecovery(const QString &key, const QString &result = {});
    void importDependency(const QString &key, const QString &source, const QString &destination);
    // False when the prefix is stopped and the caller may write. Otherwise asks to stop it, runs `retry` once it
    // is stopped, or reports to `refused`; the caller returns at once.
    bool stopFirst(const QString &prefixPath, std::function<void()> retry, std::function<void(const QString &)> refused = {});
    void openTroubleshooting();
    QProgressBar *progress;
    MountDialog *mountDialog = nullptr;
    PrefixDialog *prefixDialog = nullptr;
    QMap<QString, AppEntry> entries;
    int activeProcesses = 0;
    int stopRequests = 0;    // a stop drops a start that is still being checked
    bool closed = false;
    int scanGeneration = 0;
    bool importRunning = false, maintenanceRunning = false;
    QMap<QString, QJsonArray> chains;
    QMap<QString, QString> outputs;
    QMap<QString, qsizetype> diagnosed; // how far outputs has been searched for a missing dependency
    QMap<QString, MissingSymbol> pending;
    QSet<QString> runningApps;
    void diagnoseOutput(const QString &key, bool ended = false);
    void updateSourceChoices();
    void updateContribution();
    void refresh();
    void importBundles(const QStringList &names);
    QPushButton *appStore = nullptr;
    QPointer<AppStoreDialog> appStoreDialog;
    void updateAppStoreButton();
    void openAppStore();
    // Calls go() once an install may write into the prefix at path, which is then stopped.
    void passAppStoreInstall(const QString &path, std::function<void()> go, std::function<void(const QString &)> refused);
    void importLangid();
    void importFrameworkResources();
    void importSystemResources();
    void runResourceImport(const QString &title, const QString &logTag, const QString &what,
                           std::function<bool(const QString &, const QString &, FrameworkResources::Plan *, QString *)> planner,
                           std::function<QString(const FrameworkResources::Plan &)> summarize);
    void load();
    void launch(const QString &key, bool retry = false);
    void runCommand(const QString &label, const QStringList &args, const QString &key = {});
    QString selectedKey() const;
    void setBusy(bool busy, const QString &message);
};
