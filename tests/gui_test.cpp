// SPDX-License-Identifier: GPL-3.0-or-later
#include "window.h"
#include "appbrowser.h"
#include "prefixdialog.h"
#include "mountdialog.h"
#include "fixverifypanel.h"
#include "prdialog.h"
#include "troubleshooting.h"
#include "discovery.h"
#include "log.h"
#include "nightly_fixture.h"
#include <QSettings>
#include <QCheckBox>
#include <QCryptographicHash>
#include <QSplitter>
#include <QApplication>
#include <QFile>
#include <QBuffer>
#include <QComboBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QToolButton>
#include <QUrl>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QLineEdit>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QProgressBar>
#include <QRegularExpression>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QTextEdit>
#include <QScopeGuard>
#include <QSemaphore>
#include <QThreadPool>
#include <QtConcurrent>
#include <QtTest>
#include <QThread>
#include "prefixstate.h"
#include "safefs.h"
#include <QtEndian>

static QString bareRuntime() {
    static QTemporaryDir dir;
    QDir().mkpath(dir.path() + "/System/Library");
    return dir.path();
}
struct RecordingBrowser : AppBrowser { bool dragged = false; int selectedAtDrag = 0; void startDrag(Qt::DropActions) override { dragged = true; selectedAtDrag = selectedItems().size(); } };
class GuiTest : public QObject {
    Q_OBJECT
    static void launchSelected(Window &window) { auto *apps = window.findChild<ImportedBrowser *>("importedApps"); for (auto *item : apps->selectedItems()) emit apps->itemDoubleClicked(item); }
    static void launchSelected(Window *window) { launchSelected(*window); }
    static void dropSelected(Window &window, QListWidget *) { emit window.findChild<ImportedBrowser *>("importedApps")->bundlesDropped(window.findChild<AppBrowser *>("availableApps")->selectedBundles()); }
    QTemporaryDir isolatedHome;
    // A window whose saved selection is an ordinary built runtime, beside an installed nightly.
    static void isolateSettings(QTemporaryDir &temporary) {
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings settings("cristim", "darling-launcher"); settings.clear(); settings.setValue("recovery/remember", true);
    }
    static QString makeOtherRuntime() {
        const QString root = QDir::homePath() + "/.darling-launcher/workspaces/darling-ws";
        QDir().mkpath(root + "/image/usr/local/libexec/darling/private/etc");
        writeFile(root + "/build/src/startup/darling", fakeDarling("exit 0"), true);
        return root + "/build/src/startup/darling";
    }
    static void pickRuntime(Window &window, const QString &launcher) {
        auto *choices = window.findChild<QComboBox *>("runtimeChoices");
        QVERIFY(choices->findData(launcher) >= 0);
        choices->setCurrentIndex(choices->findData(launcher));
        QVERIFY(QMetaObject::invokeMethod(choices, "activated", Q_ARG(int, choices->currentIndex())));
    }
    static QByteArray calls(const QString &prefix) { QFile file(prefix + ".calls"); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray(); }
private slots:
    void initTestCase() {
        // No test may reach the developer's gh; the ones that need it to succeed put their own first.
        QVERIFY(isolatedHome.isValid()); QFile gh(isolatedHome.path() + "/gh"); QVERIFY(gh.open(QIODevice::WriteOnly)); gh.write("#!/bin/sh\nexit 1\n"); gh.close();
        QVERIFY(gh.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)); qputenv("PATH", isolatedHome.path().toUtf8() + ':' + qgetenv("PATH"));
    }
    void pickedNightlyIsSelectedOnceItsOwnPrefixInitializes() {
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString other = makeOtherRuntime();
        const QString nightly = makeNightly(fakeDarling("[ \"$1\" = shell ] && /bin/mkdir -p \"$DPREFIX/private/etc\"; exit 0"));
        const QString own = NightlyRuntime::sharedPrefix();
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), other); // never picked for the user
        auto *choices = window.findChild<QComboBox *>("runtimeChoices");
        QVERIFY(choices->itemText(choices->findData(nightly)).contains("unsigned"));
        pickRuntime(window, nightly);
        QTRY_COMPARE_WITH_TIMEOUT(window.findChild<QLineEdit *>("darlingField")->text(), nightly, 5000);
        QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), own);
        QSettings settings("cristim", "darling-launcher");
        QCOMPARE(settings.value("darling").toString(), nightly); QCOMPARE(settings.value("prefix").toString(), own);
        QCOMPARE(calls(own), QByteArray("status rootless=1 nonroot=unset\nshell rootless=1 nonroot=unset\n"));
        window.findChild<QPushButton *>("Stop selected prefix processes")->click();
        QTRY_VERIFY_WITH_TIMEOUT(calls(own).endsWith("shell rootless=1 nonroot=unset\nshutdown rootless=1 nonroot=unset\n"), 5000);
        // Refused until the shutdown has been handled. Leaving the nightly leaves its prefix too.
        QTRY_VERIFY_WITH_TIMEOUT((pickRuntime(window, other), window.findChild<QLineEdit *>("darlingField")->text() == other), 5000);
        QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), LauncherDiscovery::managedPrefix(LauncherDiscovery::dataRoot()));
    }
    void failedOrCancelledNightlyKeepsTheSelection_data() {
        QTest::addColumn<QByteArray>("body"); QTest::addColumn<bool>("cancel"); QTest::addColumn<QString>("expected");
        QTest::newRow("init-fails") << QByteArray("case $1 in shell) echo '16K pages'; exit 3;; esac") << false << "16K pages";
        QTest::newRow("cancelled") << QByteArray("case $1 in shell) : > \"$DPREFIX/started\"; exec /bin/sleep 3;; esac") << true << "cancelled";
        // The shell leaves a process that looks like the prefix's server; it ends with this test process.
        QTest::newRow("shutdown-fails") << QByteArray("case $1 in shell) /bin/bash -c 'exec -a darlingserver /usr/bin/tail \"$1\" -s 1 -f /dev/null --pid=\"$2\"' _ \"$DPREFIX\" $PPID >/dev/null 2>&1 & /bin/sleep 0.3; exit 1;; shutdown) exit 4;; esac")
                                        << false << "Prefix shutdown failed (exit 4)";
        QTest::newRow("shutdown-hangs") << QByteArray("case $1 in shell) exit 1;; shutdown) exec /bin/sleep 7;; esac") << false << "shutdown timed out";
        QTest::newRow("shutdown-cannot-start") << QByteArray("/bin/chmod 600 \"$0\"; exit 1") << false << "Cannot start prefix shutdown";
    }
    void failedOrCancelledNightlyKeepsTheSelection() {
        QFETCH(QByteArray, body); QFETCH(bool, cancel); QFETCH(QString, expected);
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString other = makeOtherRuntime(), nightly = makeNightly(fakeDarling(body));
        const QString own = NightlyRuntime::sharedPrefix();
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        const QString before = window.findChild<QLineEdit *>("prefixField")->text();
        QSettings settings("cristim", "darling-launcher"); settings.sync();
        const QVariant saved = settings.value("darling"), savedPrefix = settings.value("prefix");
        pickRuntime(window, nightly);
        auto *dialog = window.findChild<QDialog *>("prefixInit"); QVERIFY(dialog);
        auto *button = dialog->findChild<QPushButton *>("prefixInitCancel");
        if (cancel) { QTRY_VERIFY(QFileInfo::exists(own + "/started")); button->click(); }
        QTRY_COMPARE_WITH_TIMEOUT(button->text(), QString("Close"), 9000);
        const QString message = dialog->findChild<QLabel *>("prefixInitStatus")->text();
        QVERIFY2(message.contains(expected) && message.contains("is kept: " + own), qPrintable(message));
        QVERIFY(QFileInfo(own).isDir());
        settings.sync();
        QCOMPARE(settings.value("darling"), saved); QCOMPARE(settings.value("prefix"), savedPrefix);
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), other); QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), before);
        QCOMPARE(window.findChild<QComboBox *>("runtimeChoices")->currentData().toString(), other);
    }
    void anOrdinaryRuntimeIsInitializedAsBefore() {
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString other = makeOtherRuntime(), prefix = temporary.path() + "/prefix";
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), other);
        window.findChild<QLineEdit *>("prefixField")->setText(prefix);
        window.findChild<QPushButton *>("Initialize selected prefix")->click();
        QTRY_VERIFY_WITH_TIMEOUT(calls(prefix).startsWith("shell "), 5000);
        QVERIFY(!window.findChild<QDialog *>("prefixInit")); // no time limit, no shutdown
        QTRY_VERIFY_WITH_TIMEOUT(window.findChildren<QProcess *>().isEmpty() || window.findChildren<QProcess *>().first()->state() == QProcess::NotRunning, 5000);
        QCOMPARE(calls(prefix).count('\n'), 1); // and no `status` first
    }
    void anOlderNightlyIsListedButCannotBePicked() {
        QTemporaryDir temporary; isolateSettings(temporary);
        makeOtherRuntime();
        const QString nightly = makeNightly("#!/bin/sh\nexit 0\n");
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        auto *choices = window.findChild<QComboBox *>("runtimeChoices");
        const int index = choices->findData(nightly);
        QVERIFY(index >= 0);
        QVERIFY(!(choices->model()->flags(choices->model()->index(index, 0)) & Qt::ItemIsEnabled));
        QVERIFY(choices->itemData(index, Qt::ToolTipRole).toString().contains("too old"));
    }
    void deletedSelectedNightlyIsAnErrorNotAFallback() {
        QTemporaryDir temporary; isolateSettings(temporary);
        makeOtherRuntime();
        const QString nightly = makeNightly(fakeDarling("exit 0"));
        const QString own = NightlyRuntime::sharedPrefix(); QVERIFY(QDir().mkpath(own));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("darling", nightly); settings.setValue("prefix", own);
        QVERIFY(QDir(QDir::homePath() + "/.darling-launcher/runtimes/" + kNightlyId).removeRecursively());
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        window.offerRuntimeSetup();
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), nightly);
        QVERIFY(!window.findChild<PrefixDialog *>());
        QVERIFY(window.findChild<QComboBox *>("runtimeChoices")->currentText().contains("not usable"));
        window.findChild<QPushButton *>("Initialize selected prefix")->click();
        auto *status = window.findChild<QLabel *>("prefixInitStatus"); QVERIFY(status);
        QVERIFY2(status->text().contains("is not installed"), qPrintable(status->text()));
        QCOMPARE(calls(own), QByteArray());
        QVERIFY(calls(LauncherDiscovery::managedPrefix(LauncherDiscovery::dataRoot())).isEmpty());
    }
    void anotherNightlyFindsTheSharedPrefixNeedingAnUpdate() {
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString old = makeNightly(fakeDarling("exit 0")), newer = makeNightly(fakeDarling("exit 0"), "nightly-20261222-abcdefabcd");
        const QString shared = NightlyRuntime::sharedPrefix();
        QVERIFY(QDir().mkpath(shared + "/private/etc")); QString error; QVERIFY(NightlyRuntime::recordRuntime(old, shared, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("darling", old); settings.setValue("prefix", shared);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        pickRuntime(window, newer);
        auto *box = window.findChild<QMessageBox *>("prefixNeedsUpdate"); QVERIFY(box);
        QVERIFY2(box->text().contains(kNightlyId) && box->text().contains("nightly-20261222-abcdefabcd"), qPrintable(box->text()));
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), newer); QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), shared);
        box->close();
        window.findChild<QPushButton *>("Initialize selected prefix")->click();
        QVERIFY(window.findChild<QLabel *>("prefixInitStatus")->text().startsWith("Prefix needs update"));
        QCOMPARE(calls(shared), QByteArray());
        window.findChild<QPushButton *>("Stop selected prefix processes")->click(); // stopping is still allowed
        QTRY_COMPARE_WITH_TIMEOUT(calls(shared), QByteArray("shutdown rootless=1 nonroot=unset\n"), 5000);
    }
    void aPrefixBeingUpdatedIsNotStartedButCanBeStopped() {
        QTemporaryDir temporary; isolateSettings(temporary);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QVERIFY(writeFile(prefix + "/.darling-launcher/updates/1/journal.json", R"({"state":"applying"})"));
        QVERIFY(writeFile(runtime, fakeDarling("exit 0"), true));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        QString warnings;
        QTimer closer; connect(&closer, &QTimer::timeout, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) { warnings += box->text(); box->accept(); }
            else if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) dialog->reject();
        });
        closer.start(20);
        window.findChild<ImportedBrowser *>("importedApps")->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY2(warnings.contains("did not finish"), qPrintable(warnings));
        QCOMPARE(calls(prefix), QByteArray());
        window.findChild<QPushButton *>("Stop selected prefix processes")->click();
        QTRY_VERIFY_WITH_TIMEOUT(calls(prefix).startsWith("shutdown "), 5000);
    }
    void aNightlyIsCheckedOffTheUiThreadBeforeItsAppStarts_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"starts", "clicked-twice", "verified", "repaired", "imported", "stopped", "switched", "closed", "refused"}) QTest::newRow(how) << QString(how);
    }
    void aNightlyIsCheckedOffTheUiThreadBeforeItsAppStarts() {
        QFETCH(QString, how);
        QTemporaryDir temporary; isolateSettings(temporary);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        const QString prefix = temporary.path() + "/prefix", nightly = makeNightly(fakeDarling("exit 0"));
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QString error; QVERIFY(NightlyRuntime::recordRuntime(nightly, prefix, &error));
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        if (how == "refused")
            QVERIFY(writeFile(QDir::homePath() + "/.darling-launcher/runtimes/" + kNightlyId + "/nightly-receipt.json", "{\"manifest_sha256\":\"abc\"}"));
        const QString source = temporary.path() + "/source";
        QVERIFY(writeFile(source + "/usr/share/langid/langid.inv", "inv"));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", nightly);
        settings.setValue("runtimeRoot", QFileInfo(QFileInfo(nightly).path()).path()); settings.setValue("volume", source);
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show();
        QString warnings;
        QTimer closer; connect(&closer, &QTimer::timeout, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                warnings += box->text();
                if (auto *yes = box->button(QMessageBox::Yes)) yes->click(); else box->accept();
            } else if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) dialog->reject();
        });
        closer.start(20);
        const auto status = [&] { return window.statusBar()->currentMessage(); };
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0);
        HeldWorkers workers;
        launchSelected(window);
        QVERIFY2(status().contains("Checking the files of " + QString(kNightlyId)), qPrintable(status()));
        QVERIFY(apps->status("Applications/Fixture.app").contains("Checking"));
        QCOMPARE(calls(prefix), QByteArray());
        if (how == "clicked-twice") { launchSelected(window); QVERIFY2(status().contains("already has a running launch"), qPrintable(status())); }
        if (how == "verified" || how == "repaired") window.findChild<QPushButton *>(how == "verified" ? "Verify prefix" : "Repair prefix")->click();
        if (how == "imported")
            for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
        if (how == "stopped") window.findChild<QPushButton *>("Stop selected prefix processes")->click();
        if (how == "switched") window.findChild<QLineEdit *>("prefixField")->setText(temporary.path() + "/elsewhere");
        if (how == "closed") QVERIFY(window.close());
        workers.release();
        const bool runs = how == "starts" || how == "clicked-twice" || how == "verified";
        if (runs) QTRY_VERIFY2_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), qPrintable(status()), 5000);
        else if (how == "refused") QTRY_VERIFY2(warnings.contains("cannot be read"), qPrintable(warnings));
        else {
            const QString why = how == "imported" ? "an import began" : how == "switched" ? "the prefix or runtime changed"
                : how == "closed" ? "the launcher was closed" : "the prefix was stopped";
            const auto logged = [&] { QFile log(LauncherLog::path()); return log.open(QIODevice::ReadOnly) ? QString::fromUtf8(log.readAll()) : QString(); };
            QTRY_VERIFY2(logged().contains("Fixture not started: " + why), qPrintable(logged()));
        }
        QTest::qWait(200);
        // Verify and Repair run programs of their own; only the app's start names its executable.
        QCOMPARE(calls(prefix).count("exec ") > 0, runs || how == "verified" || how == "repaired");
        QCOMPARE(apps->status("Applications/Fixture.app").contains("Exited"), runs);
        if (how == "stopped") QVERIFY(calls(prefix).contains("shutdown "));
    }
    // As on main: a runtime that is not a nightly starts its app while the prefix is being checked.
    void anOrdinaryRuntimeStartsItsAppDuringAPrefixCheck() {
        QTemporaryDir temporary; isolateSettings(temporary);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QVERIFY(writeFile(runtime, fakeDarling("exit 0"), true));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0);
        HeldWorkers workers; // the check stays queued, so it is running as far as the window knows
        window.findChild<QPushButton *>("Verify prefix")->click();
        launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), 5000);
        QCOMPARE(calls(prefix).count("exec "), 1);
        workers.release();
        QMessageBox *box = nullptr; QTRY_VERIFY_WITH_TIMEOUT((box = window.findChild<QMessageBox *>("maintenanceResult")), 10000);
        box->accept();
    }
    void aBlockedAppIsNeverStarted() {
        QTemporaryDir temporary; isolateSettings(temporary);
        LauncherTroubleshooting::saveRecoveryChoices({false, false, false, false, {}}); // a start would ask first
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QVERIFY(writeFile(runtime, fakeDarling("exit 0"), true));
        const auto record = [](const QString &name, const QJsonValue &blocked, const QJsonArray &chain) {
            return QJsonObject{{"name", name}, {"bundle", "Applications/" + name + ".app"}, {"executable", name}, {"blocked", blocked}, {"chain", chain}};
        };
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{
            record("Store", "Not supported here.", {QJsonObject{{"library", "/usr/lib/x"}}}), record("Odd", false, {}),
            QJsonObject{{"name", "Odd"}, {"bundle", "Applications/Odd.app"}, {"executable", "Odd"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        int questions = 0;
        QTimer closer; connect(&closer, &QTimer::timeout, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()); dialog && dialog->objectName() != "blockedApp") { ++questions; dialog->reject(); }
        });
        closer.start(20);
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        for (int row = 0; row < apps->count(); ++row) {
            apps->setCurrentRow(row);
            emit apps->itemDoubleClicked(apps->item(row));
            auto *box = window.findChild<QMessageBox *>("blockedApp"); QVERIFY(box);
            const QString key = apps->item(row)->data(Qt::UserRole).toString();
            QVERIFY2(box->text().contains(key.contains("Store") ? "Not supported here." : "marks it as blocked"), qPrintable(box->text()));
            delete box;
            QVERIFY(!apps->status(key).contains("Failed"));
            window.findChild<QPushButton *>("Troubleshoot failed app…")->click(); // its chain would open the popup
        }
        QTest::qWait(200);
        QCOMPARE(questions, 0);
        QVERIFY(!window.findChild<TroubleshootingDialog *>());
        QCOMPARE(calls(prefix), QByteArray());
    }
    void anOldRecoveryPopupNeverReachesABlockedApp() {
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(prefix + "/Applications/A.app"));
        QVERIFY(QDir().mkpath(prefix + "/Applications/B.app"));
        const auto record = [](const QString &name, const QString &blocked) {
            QJsonObject o{{"name", name}, {"bundle", "Applications/" + name + ".app"}, {"executable", name},
                          {"chain", QJsonArray{QJsonObject{{"library", "/usr/lib/x"}}}}};
            if (!blocked.isEmpty()) o.insert("blocked", blocked);
            return o;
        };
        QString error;
        const auto save = [&](const QString &blocked) {
            return LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{record("A", blocked), record("B", {})}}}, &error);
        };
        QVERIFY(save({}));
        QSettings("cristim", "darling-launcher").setValue("prefix", prefix);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        const auto open = [&] {
            for (int row = 0; row < apps->count(); ++row)
                if (apps->item(row)->data(Qt::UserRole).toString() == "Applications/A.app") apps->setCurrentRow(row);
            window.findChild<QPushButton *>("Troubleshoot failed app…")->click();
        };
        const auto trash = [&](const QString &name) {
            emit window.findChild<TrashTarget *>("appTrash")->bundlesDropped({"Applications/" + name + ".app"});
        };
        open();
        QVERIFY(window.findChild<TroubleshootingDialog *>());
        trash("A"); // then a blocked app of the same name appears
        QTRY_VERIFY(!window.findChild<TroubleshootingDialog *>());
        window.findChild<QPushButton *>("undoTrash")->click();
        open();
        QVERIFY(window.findChild<TroubleshootingDialog *>());
        QVERIFY(save("Not supported here."));
        trash("B"); // loads the catalog again
        QTRY_VERIFY(!window.findChild<TroubleshootingDialog *>());
    }
    void theEntryOfAMissingAppCanBeRemoved() {
        QTemporaryDir temporary; isolateSettings(temporary);
        const QString prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(prefix));
        QString error;
        const QJsonObject record{{"name", "Gone"}, {"bundle", "Applications/Gone.app"}, {"executable", "Gone"}};
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{record}}}, &error));
        QSettings("cristim", "darling-launcher").setValue("prefix", prefix);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        QCOMPARE(apps->count(), 1);
        emit window.findChild<TrashTarget *>("appTrash")->bundlesDropped({"Applications/Gone.app"});
        QCOMPARE(apps->count(), 0);
        QVERIFY(!window.findChild<QPushButton *>("undoTrash")->isVisible());
        QVERIFY(LauncherCore::loadCatalog(prefix).value("apps").toArray().isEmpty());
    }
    void anAppStartHoldsThePrefixLockUntilItEnds() {
        QTemporaryDir temporary; isolateSettings(temporary);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        // The app runs until the test says so, for at most ten seconds.
        QVERIFY(writeFile(runtime, fakeDarling(": > \"$DPREFIX/started\"; for i in $(/usr/bin/seq 200); do [ -f \"$DPREFIX/end\" ] && break; /bin/sleep 0.05; done"), true));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        const auto writable = [&] { return SafeFs::Fd(SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, &error)).fd >= 0; };
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(prefix + "/started"), 5000);
        QVERIFY(!writable());
        QVERIFY(writeFile(prefix + "/end", ""));
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), 5000);
        QVERIFY(writable());
    }
    void init() { QVERIFY(isolatedHome.isValid()); const QString home = isolatedHome.path() + "/" + QString::number(qHash(QString(QTest::currentTestFunction()) + QTest::currentDataTag())); QVERIFY(QDir().mkpath(home)); qputenv("HOME", home.toUtf8()); qputenv("DARLING_LAUNCHER_LOCK_DIR", (isolatedHome.path() + "/locks").toUtf8()); }
    void workspacePreferencesAndEmptyStates() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QSettings settings("cristim", "darling-launcher"); settings.clear();
        const QString first = temporary.path() + "/one", second = temporary.path() + "/two";
        QVERIFY(QDir().mkpath(first)); QVERIFY(QDir().mkpath(second)); settings.setValue("prefix", first); settings.setValue("knownPrefixes", QStringList{first, second});
        QByteArray geometry, splitter;
        {
            Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
            QVERIFY(window.findChild<QLabel *>("sourceEmptyState")->isVisible()); QVERIFY(window.findChild<QLabel *>("importedEmptyState")->isVisible());
            window.findChild<QPushButton *>("emptyChooseSource")->click(); QVERIFY(window.findChild<QDialog *>("settingsDialog")->isVisible()); window.findChild<QDialog *>("settingsDialog")->hide();
            auto *choices = window.findChild<QComboBox *>("prefixChoices"); QCOMPARE(choices->count(), 2); choices->setCurrentIndex(choices->findData(second)); QVERIFY(QMetaObject::invokeMethod(choices, "activated", Q_ARG(int, choices->currentIndex())));
            QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), second); QCOMPARE(choices->toolTip(), second);
            window.findChild<QToolButton *>("GridView")->click(); window.findChild<QToolButton *>("importedGridView")->click(); window.findChild<SortHeader *>("availableSortHeader")->setSort(true, true); window.findChild<SortHeader *>("importedSortHeader")->setSort(false, true);
            window.resize(1150, 800); window.findChild<QSplitter *>("browserSplitter")->setSizes({300, 650});
            window.close(); geometry = settings.value("windowGeometry").toByteArray(); splitter = settings.value("splitterState").toByteArray(); QVERIFY(!geometry.isEmpty()); QVERIFY(!splitter.isEmpty());
        }
        Window restored({}, false, [] { return QList<SourceMount>{}; }); restored.show();
        QCOMPARE(restored.findChild<QComboBox *>("prefixChoices")->currentData().toString(), second);
        QCOMPARE(restored.findChild<AppBrowser *>("availableApps")->viewMode(), QListView::IconMode);
        QCOMPARE(restored.findChild<ImportedBrowser *>("importedApps")->iconSize(), QSize(64, 64));
        QVERIFY(restored.findChild<SortHeader *>("availableSortHeader")->bySize()); QVERIFY(restored.findChild<SortHeader *>("availableSortHeader")->descending()); QVERIFY(!restored.findChild<SortHeader *>("importedSortHeader")->bySize()); QVERIFY(restored.findChild<SortHeader *>("importedSortHeader")->descending()); QWidget reference; QVERIFY(reference.restoreGeometry(geometry)); QCOMPARE(restored.size(), reference.size().expandedTo(restored.minimumSize()));
        QCOMPARE(settings.value("splitterState").toByteArray(), splitter); QVERIFY(restored.findChild<QSplitter *>("browserSplitter")->restoreState(splitter));
        QVERIFY(!restored.findChild<QDialog *>("settingsDialog")->isVisible());
    }
    void rememberedImportRetriesAndMountLossHidesAction() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(source + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        QFile library(source + "/usr/lib/fixture.dylib"); QVERIFY(library.open(QIODevice::WriteOnly)); library.write("synthetic fixture"); library.close();
        QFile executable(runtime); QVERIFY(executable.open(QIODevice::WriteOnly)); executable.write("#!/bin/sh\nif [ -f \"$DPREFIX/usr/lib/fixture.dylib\" ]; then echo launched; exit 0; fi\nprintf 'Library not loaded: /usr/lib/fixture.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n'\nexit 1\n"); executable.close(); QVERIFY(executable.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime); settings.setValue("volume", source);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        QList<SourceMount> mounts{{source, "/dev/synthetic", "fuse", true}};
        // The mount button below needs a macOS partition to offer, whatever disks this computer has.
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly)); lsblk.write("#!/bin/sh\necho '{\"blockdevices\":[{\"path\":\"/dev/synthetic\",\"type\":\"part\",\"subsystems\":\"block:scsi:pci\",\"fstype\":\"apfs\",\"mountpoints\":[]}]}'\n"); lsblk.close(); QVERIFY(lsblk.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); }); qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        Window window({}, false, [&mounts] { return mounts; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), 5000);
        QVERIFY(QFileInfo::exists(prefix + "/usr/lib/fixture.dylib"));
        QCOMPARE(LauncherCore::loadCatalog(prefix).value("apps").toArray().first().toObject().value("chain").toArray().size(), 1);
        QVERIFY(!window.findChild<LaunchChoicesDialog *>());
        auto *popup = window.findChild<TroubleshootingDialog *>(); QVERIFY(popup); QVERIFY(popup->findChild<QCheckBox *>("importDependencyOption")->isVisible());
        mounts.clear(); window.findChild<QPushButton *>("Detect mounted macOS volumes")->click();
        QVERIFY(!popup->findChild<QCheckBox *>("importDependencyOption")->isVisible()); QVERIFY(popup->findChild<QPushButton *>("mountDependencySource")->isVisible());
    }

    void dependencyChainReusesActions() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings settings("cristim", "darling-launcher"); settings.clear();
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        qputenv("HOME", temporary.path().toUtf8()); qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(source + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        auto write = [&](const QString &file, const QByteArray &contents) { QFile output(file); if (!output.open(QIODevice::WriteOnly)) return false; output.write(contents); output.close(); return output.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        QVERIFY(write(source + "/usr/lib/a.dylib", "synthetic A")); QVERIFY(write(source + "/usr/lib/b.dylib", "synthetic B"));
        QVERIFY(write(temporary.path() + "/darling", "#!/bin/sh\nfor name in a b; do if [ ! -f \"$DPREFIX/usr/lib/$name.dylib\" ]; then printf 'Library not loaded: /usr/lib/%s.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n' \"$name\"; exit 1; fi; done\necho launched; exit 0\n"));
        QVERIFY(write(temporary.path() + "/codex", "#!/bin/sh\necho started\n/usr/bin/sleep 2\necho finished\n"));
        QVERIFY(write(temporary.path() + "/gh", "#!/bin/sh\nprintf '%s\\n' \"$*\" >> '" + temporary.path().toUtf8() + "/gh-calls'\nexit 0\n"));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error)); settings.setValue("prefix", prefix); settings.setValue("volume", source); settings.setValue("darling", temporary.path() + "/darling");
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        int failurePrompts = 0;
        QTimer approval; connect(&approval, &QTimer::timeout, [&] {
            if (auto *choices = window.findChild<LaunchChoicesDialog *>()) {
                if (choices->property("failurePreferences").toBool()) {
                    ++failurePrompts; choices->findChild<QCheckBox *>("launchImportOption")->setChecked(true); choices->findChild<QCheckBox *>("launchReportOption")->setChecked(true); QCOMPARE(choices->findChild<QCheckBox *>("launchAiOption")->isEnabled(), BackgroundFix::unavailable().isEmpty()); choices->findChild<QComboBox *>("launchAgent")->setCurrentText("codex");
                }
                choices->accept();
            }
        }); approval.start(10);
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited successfully"), 5000); QCOMPARE(failurePrompts, 1);
        const auto chain = LauncherCore::loadCatalog(prefix).value("apps").toArray().first().toObject().value("chain").toArray(); QCOMPARE(chain.size(), 2);
        auto drafts = window.findChildren<QDialog *>("issueApprovalDialog"); QCOMPARE(drafts.size(), 1); const QString body = drafts.first()->findChild<QTextEdit *>("issueBody")->toPlainText(); QVERIFY(body.contains("/usr/lib/a.dylib")); QVERIFY(body.contains("/usr/lib/b.dylib"));
        QFile calls(temporary.path() + "/gh-calls"); QVERIFY(calls.open(QIODevice::ReadOnly)); QVERIFY(!calls.readAll().contains("issue create"));
    }

    void rememberedAgentChoiceStartsNoProcess_data() {
        QTest::addColumn<QString>("output");
        QTest::newRow("crash") << "printf 'Segmentation fault\\n'";
        QTest::newRow("missing-library") << "printf 'Library not loaded: /usr/lib/a.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n'";
    }
    void rememberedAgentChoiceStartsNoProcess() {
        QFETCH(QString, output);
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings settings("cristim", "darling-launcher"); settings.clear();
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        qputenv("HOME", temporary.path().toUtf8()); qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", started = temporary.path() + "/started";
        QVERIFY(QDir().mkpath(source + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        auto write = [&](const QString &name, const QString &contents) { QFile file(temporary.path() + '/' + name); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents.toUtf8()); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        for (const char *tool : {"claude", "codex", "opencode", "git"}) QVERIFY(write(tool, "#!/bin/sh\necho " + QString(tool) + " >> '" + started + "'\n"));
        QVERIFY(write("gh", "#!/bin/sh\n[ \"$1\" = auth ] && exit 0\necho gh >> '" + started + "'\n")); // the popup asks for the sign-in state
        QVERIFY(write("darling", "#!/bin/sh\n" + output + "\nexit 1\n"));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        settings.setValue("prefix", prefix); settings.setValue("darling", temporary.path() + "/darling");
        QVERIFY(QDir().mkpath(temporary.path() + "/.claude")); QVERIFY(write(".claude/.credentials.json", "{\"claudeAiOauth\": {\"refreshToken\": \"r\", \"expiresAt\": 4102444800000}}")); // a dummy login
        LauncherTroubleshooting::saveRecoveryChoices({false, false, true, true, "claude"});
        QVERIFY(LauncherTroubleshooting::recoveryChoices().ai);
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(window.findChild<TroubleshootingDialog *>(), 5000);
        QTest::qWait(1000);
        QVERIFY2(!QFileInfo::exists(started), "a process was started for a remembered agent choice");
        // Where a sandbox works, the remembered choice still only asks which repository.
        QTRY_COMPARE(window.findChild<QDialog *>("fixConfirmDialog") != nullptr, BackgroundFix::unavailable().isEmpty());
    }

    void aRefusedRememberedAgentIsCheckedOnceUntilThePopupCloses() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings settings("cristim", "darling-launcher"); settings.clear();
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", probes = temporary.path() + "/probes";
        QVERIFY(QDir().mkpath(source + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        auto write = [&](const QString &name, const QString &contents) { QFile file(temporary.path() + '/' + name); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents.toUtf8()); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        // Every check of the agent starts with one probe of the sandbox.
        QVERIFY(write("bwrap", "#!/bin/sh\necho >> '" + probes + "'\n"));
        QVERIFY(write("opencode", "#!/bin/sh\n"));
        QVERIFY(write("darling", "#!/bin/sh\nprintf 'Library not loaded: /usr/lib/a.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n'\nexit 1\n"));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        settings.setValue("prefix", prefix); settings.setValue("darling", temporary.path() + "/darling");
        LauncherTroubleshooting::saveRecoveryChoices({false, false, true, true, "opencode"});
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(window.findChild<TroubleshootingDialog *>(), 5000);
        QPointer<TroubleshootingDialog> popup = window.findChild<TroubleshootingDialog *>();
        const auto count = [&] { QFile file(probes); return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0; };
        QTRY_VERIFY_WITH_TIMEOUT(count() >= 2, 10000); // the popup's own probe, then the check's
        QTest::qWait(1000);
        const auto once = count();
        QTest::qWait(7000); // the source refresh runs every 3 seconds
        QCOMPARE(count(), once);
        popup->close();
        QTRY_VERIFY(!popup);
        window.findChild<QPushButton *>("Troubleshoot failed app…")->click();
        QTRY_VERIFY_WITH_TIMEOUT(count() > once + 1, 10000); // the new popup's probe, and the check again
    }

    void theStopButtonFollowsRunningFixes() {
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        auto *stop = window.findChild<QPushButton *>("Stop background agents"); QVERIFY(stop && stop->isHidden());
        // Refused before anything is fetched, but only after the event loop runs.
        BackgroundFix job({"claude", "not-a-repository", {}}, &window); job.start();
        QVERIFY(!stop->isHidden()); QTRY_VERIFY(stop->isHidden());
    }

    void failurePreferencesRepeatUntilRemembered_data() {
        QTest::addColumn<QString>("mode");
        for (const QString &mode : {"generic", "dependency", "invalid-runtime", "failed-to-start"}) QTest::newRow(qPrintable(mode)) << mode;
    }
    void failurePreferencesRepeatUntilRemembered() {
        QFETCH(QString, mode);
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings settings("cristim", "darling-launcher"); settings.clear();
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(prefix)); QString error;
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error)); settings.setValue("prefix", prefix);
        QFile executable(runtime); QVERIFY(executable.open(QIODevice::WriteOnly));
        executable.write(mode == "failed-to-start" ? "#!/nonexistent/fixture-interpreter\n" : mode == "dependency" ? "#!/bin/sh\nprintf 'Library not loaded: /usr/lib/fixture.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n'\nexit 1\n" : "#!/bin/sh\necho unrelated failure\nexit 1\n"); executable.close(); QVERIFY(executable.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly)); lsblk.write("#!/bin/sh\necho '{\"blockdevices\":[]}'\n"); lsblk.close(); QVERIFY(lsblk.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); }); qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("darlingField")->setText(mode == "invalid-runtime" ? temporary.path() + "/absent" : runtime); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0);
        int before = 0, failures = 0; bool noMacDisabled = false;
        QTimer approvals; connect(&approvals, &QTimer::timeout, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) box->accept();
            if (auto *dialog = window.findChild<LaunchChoicesDialog *>()) {
                if (dialog->property("failurePreferences").toBool()) {
                    ++failures; auto *copy = dialog->findChild<QCheckBox *>("launchImportOption"); noMacDisabled = copy->isVisible() && !copy->isEnabled() && !dialog->findChild<QPushButton *>("launchMountSource")->isVisible();
                    dialog->findChild<QCheckBox *>("rememberLaunchChoices")->setChecked(failures == 2);
                } else ++before;
                dialog->accept();
            }
        }); approvals.start(10);
        QTest::qWait(100);
        launchSelected(window); QTRY_COMPARE(failures, 1); QCOMPARE(before, 1); QVERIFY(noMacDisabled);
        launchSelected(window); QTRY_COMPARE(failures, 2); QCOMPARE(before, 2); QVERIFY(LauncherTroubleshooting::recoveryChoices().remember);
        launchSelected(window); QTest::qWait(200); QCOMPARE(failures, 2); QCOMPARE(before, 2);
        QVERIFY(window.findChild<TroubleshootingDialog *>());
    }

    void invalidRuntimeShowsFailedState() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        const QString prefix = temporary.path() + "/prefix"; QVERIFY(QDir().mkpath(prefix)); QString error;
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings("cristim", "darling-launcher").setValue("prefix", prefix);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        window.findChild<QLineEdit *>("darlingField")->setText(temporary.path() + "/missing-runtime");
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0);
        QTimer::singleShot(0, &window, [] { for (auto *widget : QApplication::topLevelWidgets()) if (auto *box = qobject_cast<QMessageBox *>(widget)) box->accept(); });
        launchSelected(window); QCOMPARE(apps->status("Applications/Fixture.app"), "Failed to start");
        QVERIFY(!window.findChild<QTextEdit *>("failureLog")); QVERIFY(!window.findChild<QLabel *>("failureSummary"));
        { auto *icon = window.findChild<QPushButton *>("Troubleshoot failed app…"); QVERIFY(!icon->isVisible());
          QTest::mouseMove(apps->viewport(), QPoint(2000, 2000)); QVERIFY(!icon->isVisible());
          QTest::mouseMove(apps->viewport(), apps->visualRect(apps->model()->index(0, 0)).center()); QTRY_VERIFY(icon->isVisible());
          QTest::mouseMove(apps->viewport(), QPoint(apps->viewport()->width() - 2, apps->viewport()->height() - 2)); QTRY_VERIFY(!icon->isVisible()); }
        window.findChild<QPushButton *>("Troubleshoot failed app…")->click(); auto *popup = window.findChild<TroubleshootingDialog *>(); QVERIFY(popup);
        popup->findChild<QPushButton *>("showDependencyDetails")->click(); QVERIFY(popup->findChild<QTextEdit *>("troubleshootingData")->toPlainText().contains("Select an executable"));
        window.findChild<QComboBox *>("appFilter")->setCurrentIndex(1); QVERIFY(apps->item(0)->isHidden()); window.findChild<QComboBox *>("appFilter")->setCurrentIndex(2); QVERIFY(!apps->item(0)->isHidden());
    }
    void browserActivityAndSort() {
        ImportedBrowser browser; browser.showPreviews({{"Applications/B.app", "Beta", {}, 20}, {"Applications/A.app", "Alpha", {}, 10}});
        browser.setSorting(false, false); QCOMPARE(browser.item(0)->text(), "Alpha"); browser.setSorting(true, true); QCOMPARE(browser.item(0)->text(), "Beta");
        browser.setActivity("Applications/A.app", AppBrowser::State::Importing, 50); QVERIFY(browser.status("Applications/A.app").contains("50%"));
        browser.setActivity("Applications/A.app", AppBrowser::State::Launching); browser.setFilter(AppBrowser::Filter::Running); QVERIFY(!browser.item(1)->isHidden()); QVERIFY(browser.item(0)->isHidden());
        browser.setActivity("Applications/A.app", AppBrowser::State::Failed); QVERIFY(browser.item(1)->isHidden()); browser.setFilter(AppBrowser::Filter::Failed); QVERIFY(!browser.item(1)->isHidden());
    }
    void searchAndFilters() {
        AppBrowser browser;
        browser.showPreviews({{"Applications/A.app", "Calculator", {}, 10}, {"Applications/B.app", "Calendar", {}, 20}, {"Applications/C.app", "Notes", {}, 30}});
        browser.setSearch("CAL"); QVERIFY(!browser.item(0)->isHidden()); QVERIFY(!browser.item(1)->isHidden()); QVERIFY(browser.item(2)->isHidden());
        browser.setImportedBundles({"Applications/B.app"}); browser.setFilter(AppBrowser::Filter::Imported);
        QVERIFY(browser.item(0)->isHidden()); QVERIFY(!browser.item(1)->isHidden());
        browser.selectAll(); QCOMPARE(browser.selectedBundles(), QStringList{"Applications/B.app"});
        browser.setFilter(AppBrowser::Filter::NotImported); QVERIFY(!browser.item(0)->isHidden()); QVERIFY(browser.item(1)->isHidden());
        browser.setSearch({}); browser.setAppState("Applications/C.app", AppBrowser::Filter::Failed); browser.setFilter(AppBrowser::Filter::Failed);
        QVERIFY(!browser.item(2)->isHidden()); QVERIFY(browser.item(1)->isHidden());
        browser.setAppState("Applications/C.app", AppBrowser::Filter::Running); QVERIFY(browser.item(2)->isHidden());
        browser.setFilter(AppBrowser::Filter::Running); QVERIFY(!browser.item(2)->isHidden());
    }

    void unsuitableMountsExplainDisabledChoices() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString mount = temporary.path() + "/recovery"; QVERIFY(QDir().mkpath(mount + "/root/Firmware"));
        Window window({}, false, [mount] { return QList<SourceMount>{{mount, "/dev/synthetic", "fuse", true}}; });
        auto *choices = window.findChild<QComboBox *>("mountedSourceChoices"); QVERIFY(choices); QCOMPARE(choices->count(), 2);
        QVERIFY(choices->currentText().startsWith("No usable sources"));
        QVERIFY(!(choices->model()->flags(choices->model()->index(1, 0)) & Qt::ItemIsEnabled));
        QVERIFY(window.findChild<QLabel *>("mountedSourceSummary")->text().contains("0 suitable"));
    }
    void runtimeDetectionRefresh() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        const QString installed = temporary.path() + "/system", built = QDir::homePath() + "/.darling-launcher/workspaces/darling-workspace";
        QVERIFY(QDir().mkpath(installed + "/bin")); QVERIFY(QDir().mkpath(installed + "/libexec/darling/private/etc"));
        QFile system(installed + "/bin/darling"); QVERIFY(system.open(QIODevice::WriteOnly)); system.close(); QVERIFY(system.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        auto previousPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", previousPath); });
        qputenv("PATH", (installed + "/bin").toUtf8());
        Window window; window.show();
        QVERIFY(window.findChild<QLineEdit *>("darlingField")->text().isEmpty());
        QVERIFY(QDir().mkpath(built + "/build/src/startup")); QVERIFY(QDir().mkpath(built + "/image/usr/local/libexec/darling/private/etc"));
        QFile launcher(built + "/build/src/startup/darling"); QVERIFY(launcher.open(QIODevice::WriteOnly)); launcher.close(); QVERIFY(launcher.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        window.detectRuntime();
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), launcher.fileName());
        QCOMPARE(window.findChild<QLineEdit *>("runtimeRootField")->text(), built + "/image/usr/local");
        QVERIFY(!window.findChild<QWidget *>("Detect paths"));
    }
    void rubberBandOnBlankSpaceDragOnApps() {
        AppBrowser browser; browser.resize(500, 300);
        browser.showPreviews({{"Applications/A.app", "Calculator", {}, 10}, {"Applications/B.app", "Calendar", {}, 20}, {"Applications/C.app", "Notes", {}, 30}}); browser.show();
        QVERIFY(QTest::qWaitForWindowExposed(&browser));
        const QModelIndex first = browser.model()->index(0, 0), second = browser.model()->index(1, 0), third = browser.model()->index(2, 0);
        const QPoint onApp = browser.contentRect(first).center(), blank(browser.visualRect(first).right() - SortHeader::SizeColumnWidth - 10, browser.visualRect(first).center().y());
        QVERIFY(!browser.onContent(first, blank));
        browser.selectAll(); QCOMPARE(browser.selectedItems().size(), 3);
        QTest::mousePress(browser.viewport(), Qt::LeftButton, Qt::NoModifier, browser.contentRect(second).center());
        QCOMPARE(browser.selectedItems().size(), 3);
        QTest::mouseRelease(browser.viewport(), Qt::LeftButton, Qt::NoModifier, browser.contentRect(second).center());
        browser.selectAll();
        QTest::mousePress(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(browser.visualRect(first).right() - SortHeader::SizeColumnWidth - 10, browser.visualRect(first).top() + 1));
        QCOMPARE(browser.selectedItems().size(), 0);
        QTest::mouseMove(browser.viewport(), QPoint(browser.visualRect(second).right() - SortHeader::SizeColumnWidth - 10, browser.visualRect(second).bottom() - 1));
        QTest::mouseMove(browser.viewport(), QPoint(10, browser.visualRect(second).center().y()));
        QTest::mouseRelease(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(10, browser.visualRect(second).center().y()));
        QCOMPARE(browser.selectedBundles(), (QStringList{"Applications/A.app", "Applications/B.app"})); Q_UNUSED(onApp); Q_UNUSED(third);
        browser.setGridView(true); QTRY_VERIFY(browser.visualRect(first).width() <= 130);
        const QRect cell = browser.visualRect(first), content = browser.contentRect(first);
        QVERIFY(content.isValid()); QVERIFY(browser.onContent(first, QPoint(cell.center().x(), cell.top() + 30))); QVERIFY(!browser.onContent(first, QPoint(cell.left() - 3, cell.top() + 40)));
        browser.selectAll(); QTest::mousePress(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(cell.center().x(), cell.top() + 30)); QCOMPARE(browser.selectedItems().size(), 3);
        QTest::mouseRelease(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(cell.center().x(), cell.top() + 30));
        QTest::mousePress(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(cell.left() - 3, cell.top() + 40)); QCOMPARE(browser.selectedItems().size(), 0);
        QTest::mouseRelease(browser.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(cell.left() - 3, cell.top() + 40));
    }
    void draggingSelectedAppsKeepsSelection_data() { QTest::addColumn<bool>("grid"); QTest::newRow("list") << false; QTest::newRow("grid") << true; }
    void draggingSelectedAppsKeepsSelection() {
        QFETCH(bool, grid);
        RecordingBrowser browser; browser.resize(600, 400);
        browser.showPreviews({{"Applications/A.app", "Calculator", {}, 10}, {"Applications/B.app", "Calendar", {}, 20}, {"Applications/C.app", "Notes", {}, 30}}); browser.setGridView(grid); browser.show();
        QVERIFY(QTest::qWaitForWindowExposed(&browser)); if (grid) QTRY_VERIFY(browser.visualRect(browser.model()->index(0, 0)).width() <= 130);
        browser.selectAll(); const QPoint start = browser.contentRect(browser.model()->index(1, 0)).center();
        QTest::mousePress(browser.viewport(), Qt::LeftButton, Qt::NoModifier, start);
        QTest::mouseMove(browser.viewport(), start + QPoint(30, 30)); QTest::mouseMove(browser.viewport(), start + QPoint(60, 60));
        QVERIFY(browser.dragged); QCOMPARE(browser.selectedAtDrag, 3);
        QTest::mouseRelease(browser.viewport(), Qt::LeftButton, Qt::NoModifier, start + QPoint(60, 60));
    }
    void fileManagerDropsImportBundlesFromTheMountedVolume() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear();
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix", app = volume + "/Applications/Fixture.app", outside = temporary.path() + "/Elsewhere.app";
        QVERIFY(QDir().mkpath(app + "/Contents/MacOS")); QVERIFY(QDir().mkpath(prefix)); QVERIFY(QDir().mkpath(outside));
        QFile plist(app + "/Contents/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly)); plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Fixture</string></dict></plist>"); plist.close();
        QFile executable(app + "/Contents/MacOS/Fixture"); QVERIFY(executable.open(QIODevice::WriteOnly)); executable.write("fixture"); executable.close();
        Window window({}, false, [volume] { return QList<SourceMount>{{volume, "/dev/synthetic", "fuse", true}}; }); window.show();
        window.findChild<QLineEdit *>("volumeField")->setText(volume); window.findChild<QLineEdit *>("prefixField")->setText(prefix);
        window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        QMimeData outsideMime; outsideMime.setUrls({QUrl::fromLocalFile(outside)});
        QDragEnterEvent outsideEnter(QPoint(10, 10), Qt::CopyAction, &outsideMime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &outsideEnter);
        QDropEvent rejected(QPointF(10, 10), Qt::CopyAction, &outsideMime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &rejected); QVERIFY(rejected.isAccepted());
        QVERIFY(window.statusBar()->currentMessage().contains("Elsewhere.app")); QCOMPARE(apps->count(), 0);
        QMimeData mime; mime.setUrls({QUrl::fromLocalFile(app)});
        QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &enter); QVERIFY(enter.isAccepted());
        QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &drop); QVERIFY(drop.isAccepted());
        QTRY_COMPARE_WITH_TIMEOUT(apps->count(), 1, 5000); QCOMPARE(apps->item(0)->data(Qt::UserRole).toString(), "Applications/Fixture.app");
    }
    void dragSourceAndTargetAgreeOnTheMimeType() {
        AppBrowser source; source.showPreviews({{"Applications/A.app", "Calc", {}, 10}}); source.selectAll();
        std::unique_ptr<QMimeData> mime(source.model()->mimeData(source.selectionModel()->selectedIndexes()));
        QVERIFY(mime); qDebug() << "FORMATS" << mime->formats();
        ImportedBrowser target; QVERIFY(target.acceptDrops()); QVERIFY(target.viewport()->acceptDrops());
        QDragEnterEvent enter(QPoint(5, 5), Qt::CopyAction, mime.get(), Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(target.viewport(), &enter); QVERIFY(enter.isAccepted());
        QDragMoveEvent move(QPoint(6, 6), Qt::CopyAction, mime.get(), Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(target.viewport(), &move); QVERIFY(move.isAccepted());
    }
    void importedPaneIsTheDropTargetAtItsCenter() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear();
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.resize(1200, 800); window.show(); QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        for (const QPoint point : {apps->viewport()->rect().center(), QPoint(20, 20), QPoint(apps->viewport()->width() - 20, apps->viewport()->height() - 20)}) {
            QWidget *widget = window.childAt(window.mapFromGlobal(apps->viewport()->mapToGlobal(point)));
            while (widget && !widget->acceptDrops()) widget = widget->parentWidget();
            qDebug() << "TARGET" << point << widget; QCOMPARE(widget, apps->viewport());
        }
    }
    void clickingHeadersSortsByNameOrSize() {
        SortHeader header; QSignalSpy spy(&header, &SortHeader::sortChanged);
        header.findChild<QPushButton *>("sortBySize")->click(); QCOMPARE(spy.takeLast(), (QList<QVariant>{true, false}));
        header.findChild<QPushButton *>("sortBySize")->click(); QCOMPARE(spy.takeLast(), (QList<QVariant>{true, true}));
        header.findChild<QPushButton *>("sortByName")->click(); QCOMPARE(spy.takeLast(), (QList<QVariant>{false, false}));
        header.findChild<QPushButton *>("sortByName")->click(); QCOMPARE(spy.takeLast(), (QList<QVariant>{false, true}));
        AppBrowser browser; browser.showPreviews({{"Applications/A.app", "Alpha", {}, 300}, {"Applications/B.app", "Beta", {}, 100}}); browser.setSorting(true, false);
        QCOMPARE(browser.item(0)->data(Qt::UserRole).toString(), "Applications/B.app");
    }
    void switchingViewModesKeepsTheImportedPaneAcceptingDrops() {
        ImportedBrowser browser; QVERIFY(browser.viewport()->acceptDrops());
        browser.setGridView(true); QVERIFY(browser.viewport()->acceptDrops()); QVERIFY(browser.dragEnabled());
        browser.setGridView(false); QVERIFY(browser.viewport()->acceptDrops()); QVERIFY(browser.dragEnabled());
        AppBrowser source; source.setGridView(true); QVERIFY(!source.viewport()->acceptDrops()); QVERIFY(source.dragEnabled());
    }
    void iconViewsAndSelection() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QImage image(64, 64, QImage::Format_ARGB32); image.fill(Qt::green);
        QByteArray png; QBuffer buffer(&png); QVERIFY(buffer.open(QIODevice::WriteOnly)); QVERIFY(image.save(&buffer, "PNG"));
        QByteArray icns = "icns";
        auto appendLength = [](QByteArray &data, quint32 length) { quint32 big = qToBigEndian(length); data.append(reinterpret_cast<const char *>(&big), 4); };
        appendLength(icns, quint32(16 + png.size())); icns += "icp6"; appendLength(icns, quint32(8 + png.size())); icns += png;
        QString iconPath = temporary.path() + "/App.icns"; QFile file(iconPath); QVERIFY(file.open(QIODevice::WriteOnly)); file.write(icns); file.close();
        AppBrowser browser; browser.resize(500, 350);
        browser.showPreviews({{"Applications/One.app", "Friendly One", iconPath, 1250000}, {"Applications/Two.app", "Two", iconPath, 2000}, {"Applications/Three.app", "Three", {}, 3000}});
        browser.show(); QTest::qWait(30);
        QCOMPARE(browser.item(0)->text(), "Friendly One");
        QCOMPARE(browser.item(0)->icon().pixmap(64, 64).toImage().pixelColor(32, 32), QColor(Qt::green));
        QVERIFY(browser.item(0)->toolTip().contains("MB")); QCOMPARE(browser.iconSize(), QSize(32, 32));
        QTest::mouseClick(browser.viewport(), Qt::LeftButton, Qt::NoModifier, browser.contentRect(browser.model()->index(0, 0)).center());
        QTest::keyClick(&browser, Qt::Key_A, Qt::ControlModifier); QCOMPARE(browser.selectedBundles().size(), 3);
        QTest::mouseClick(browser.viewport(), Qt::LeftButton, Qt::NoModifier, browser.contentRect(browser.model()->index(0, 0)).center());
        QTest::mouseClick(browser.viewport(), Qt::LeftButton, Qt::ShiftModifier, browser.contentRect(browser.model()->index(2, 0)).center()); QCOMPARE(browser.selectedBundles().size(), 3);
        QTest::mouseClick(browser.viewport(), Qt::LeftButton, Qt::ControlModifier, browser.contentRect(browser.model()->index(1, 0)).center()); QCOMPARE(browser.selectedBundles().size(), 2);
        browser.setGridView(true); QCOMPARE(browser.viewMode(), QListView::IconMode); QCOMPARE(browser.iconSize(), QSize(64, 64)); QCOMPARE(browser.selectedBundles().size(), 2);
        browser.setGridView(false); QCOMPARE(browser.viewMode(), QListView::ListMode); QCOMPARE(browser.selectedBundles().size(), 2);
    }
    void reuseMountedPartitionAndImport() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString first = temporary.path() + "/mounted one", second = temporary.path() + "/mounted two", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(first + "/System/Applications/Utilities/Fixture.app/Contents/MacOS"));
        QVERIFY(QDir().mkpath(first + "/System/Library")); QVERIFY(QDir().mkpath(second + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        QFile metadata(first + "/System/Applications/Utilities/Fixture.app/Contents/Info.plist"); QVERIFY(metadata.open(QIODevice::WriteOnly));
        metadata.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Fixture</string><key>CFBundleDisplayName</key><string>Mounted Fixture</string></dict></plist>"); metadata.close();
        QFile executable(first + "/System/Applications/Utilities/Fixture.app/Contents/MacOS/Fixture"); QVERIFY(executable.open(QIODevice::WriteOnly)); executable.write("synthetic private fixture"); executable.close();
        QList<SourceMount> records{{first, "/dev/synthetic1", "fuse", true}, {second, "/dev/synthetic1", "fuse", true}};
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly));
        QByteArray json = QJsonDocument(QJsonObject{{"blockdevices", QJsonArray{QJsonObject{{"path", "/dev/synthetic1"}, {"type", "part"}, {"subsystems", "block:scsi:pci"}, {"fstype", "apfs"}, {"mountpoints", QJsonArray{first, second}}}}}}).toJson(QJsonDocument::Compact);
        lsblk.write("#!/bin/sh\nprintf '%s' '" + json + "'\n"); lsblk.close(); QVERIFY(lsblk.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        auto originalPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", originalPath); });
        qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath);
        Window window({}, false, [&records] { return records; }); window.show();
        auto *choices = window.findChild<QComboBox *>("mountedSourceChoices"); QCOMPARE(choices->count(), 3);
        QCOMPARE(window.findChild<QLineEdit *>("volumeField")->text(), QString());
        window.findChild<QPushButton *>("Mount macOS source…")->click();
        auto *dialog = window.findChild<MountDialog *>(); QVERIFY(dialog);
        auto *partitions = dialog->findChild<QComboBox *>("mountPartitions"); QTRY_COMPARE(partitions->count(), 2); partitions->setCurrentIndex(1);
        auto *sources = dialog->findChild<QComboBox *>("existingPartitionSources"); QCOMPARE(sources->count(), 3); QCOMPARE(sources->currentIndex(), 0);
        QVERIFY(!dialog->findChild<QPushButton *>("mountReadOnly")->isEnabled()); QVERIFY(!dialog->findChild<QPushButton *>("useExistingSource")->isEnabled());
        sources->setCurrentIndex(sources->findData(first)); dialog->findChild<QPushButton *>("useExistingSource")->click();
        QCOMPARE(window.findChild<QLineEdit *>("volumeField")->text(), first);
        window.findChild<QLineEdit *>("prefixField")->setText(prefix); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        auto *available = window.findChild<QListWidget *>("availableApps"); QTRY_COMPARE(available->count(), 1); QCOMPARE(available->item(0)->text(), QString("Mounted Fixture"));
        available->item(0)->setSelected(true); dropSelected(window, available);
        QTRY_VERIFY(QFileInfo::exists(prefix + "/Applications/Fixture.app/Contents/MacOS/Fixture"));
        QVERIFY(!dialog->isMounting());
        records.removeLast(); QTRY_COMPARE_WITH_TIMEOUT(choices->count(), 2, 5000);
        QSettings("cristim", "darling-launcher").remove("volume");
        Window startup({}, false, [&records] { return records; }); startup.show();
        QCOMPARE(startup.findChild<QLineEdit *>("volumeField")->text(), first);
        QTRY_COMPARE(startup.findChild<QListWidget *>("availableApps")->count(), 1);
        records.clear(); window.findChild<QPushButton *>("Detect mounted macOS volumes")->click(); QCOMPARE(choices->count(), 1);
        auto *refresh = dialog->findChild<QPushButton *>("refreshPartitions"); QVERIFY(refresh); refresh->click(); QTRY_COMPARE(sources->count(), 1); QVERIFY(!dialog->findChild<QPushButton *>("useExistingSource")->isEnabled());
    }
    void settingsAreSeparate() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        Window window; window.show();
        auto *settings = window.findChild<QDialog *>("settingsDialog"); QVERIFY(settings); QVERIFY(!settings->isVisible());
        QVERIFY(settings->isAncestorOf(window.findChild<QLineEdit *>("volumeField")));
        QVERIFY(settings->isAncestorOf(window.findChild<QPushButton *>("Create prefix")));
        QVERIFY(window.findChild<QListWidget *>("availableApps")->isVisible());
        QVERIFY(!window.findChild<QTextEdit *>("failureLog"));
        QVERIFY(!window.findChild<QWidget *>("contributionPanel"));
        window.findChild<QPushButton *>("openSettings")->click(); QVERIFY(settings->isVisible());
        QVERIFY(window.findChild<QLineEdit *>("volumeField")->isVisible());
        QVERIFY(!window.findChild<QWidget *>("Apply settings")); QVERIFY(window.findChild<QLabel *>("logPath")->text().endsWith(QDir::homePath() + "/.darling-launcher/logs/launcher.log"));

    }
    void runningPrefixIsStoppedOnlyOnConfirmation_data() {
        QTest::addColumn<bool>("confirm");
        QTest::newRow("yes") << true;
        QTest::newRow("no") << false;
    }
    void theStopQuestionIsAskedAgainWhenTheListChanges() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling", proc = temporary.path() + "/proc";
        QVERIFY(QDir().mkpath(source + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        auto put = [](const QString &path, const QByteArray &data) { QDir().mkpath(QFileInfo(path).absolutePath()); QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data); };
        put(source + "/usr/share/langid/langid.inv", "inv"); put(prefix + "/.init.pid", "999999999");
        put(runtime, "#!/bin/sh\nrm \"$DPREFIX/.init.pid\"; touch \"$DPREFIX/stopped\"\n");
        QVERIFY(QFile::setPermissions(runtime, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        put(proc + "/999999999/stat", "999999999 (darlingserver) S 1 0 0"); put(proc + "/999999999/cmdline", "darlingserver");
        QVERIFY(QFile::link("/usr/libexec/darling/bin/darlingserver", proc + "/999999999/exe"));
        const auto real = PrefixState::systemProcFs(); PrefixState::systemProcFs().procRoot = proc;
        const auto restore = qScopeGuard([&] { PrefixState::systemProcFs() = real; });
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime); settings.setValue("volume", source);
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        QStringList questions;
        QTimer answer;
        connect(&answer, &QTimer::timeout, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            if (box->windowTitle() != "Stop the prefix?") { box->accept(); return; }
            QCOMPARE(box->textFormat(), Qt::PlainText);
            questions << box->text();
            if (questions.size() == 1) { put(proc + "/999999998/stat", "999999998 (new) S 999999999 0 0"); put(proc + "/999999998/cmdline", "LateApp"); }
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(20);
        for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(prefix + "/usr/share/langid/langid.inv"), 5000);
        QCOMPARE(questions.size(), 2);
        QVERIFY(!questions[0].contains("LateApp")); QVERIFY(questions[1].contains("LateApp"));
    }
    // Without DARLING_ROOTLESS a nightly refuses to run at all, so its shutdown would not reach the prefix.
    void theImportsShutdownRunsANightlyRootless() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(source + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        QVERIFY(writeFile(source + "/usr/share/langid/langid.inv", "inv"));
        QVERIFY(writeFile(prefix + "/.init.pid", QByteArray::number(QCoreApplication::applicationPid())));
        const QString nightly = makeNightly(fakeDarling("[ \"$1\" = shutdown ] && /bin/rm \"$DPREFIX/.init.pid\"; exit 0"));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", nightly); settings.setValue("volume", source);
        qputenv("DARLING_NONROOT", "1"); const auto unset = qScopeGuard([] { qunsetenv("DARLING_NONROOT"); });
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        QTimer answer;
        connect(&answer, &QTimer::timeout, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) box->button(box->windowTitle() == "Stop the prefix?" ? QMessageBox::Yes : QMessageBox::Ok)->click();
        });
        answer.start(20);
        for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(prefix + "/.init.pid"), 5000);
        QFile calls(prefix + ".calls"); QVERIFY(calls.open(QIODevice::ReadOnly));
        QCOMPARE(calls.readAll(), QByteArray("shutdown rootless=1 nonroot=unset\n"));
    }
    void runningPrefixIsStoppedOnlyOnConfirmation() {
        QFETCH(bool, confirm);
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(source + "/usr/lib")); QVERIFY(QDir().mkpath(source + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        auto put = [](const QString &path, const QByteArray &data) { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data); };
        put(source + "/usr/lib/fixture.dylib", "synthetic fixture"); put(source + "/usr/share/langid/langid.inv", "inv");
        put(runtime, "#!/bin/sh\nif [ \"$1\" = shutdown ]; then rm \"$DPREFIX/.init.pid\"; touch \"$DPREFIX/stopped\"; exit 0; fi\nif [ -f \"$DPREFIX/usr/lib/fixture.dylib\" ]; then echo launched; exit 0; fi\nprintf 'Library not loaded: /usr/lib/fixture.dylib\\n  Referenced from: /Applications/Fixture.app/Contents/MacOS/Fixture\\n  Reason: image not found\\n'\nexit 1\n");
        QVERIFY(QFile::setPermissions(runtime, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        put(prefix + "/.init.pid", QByteArray::number(QCoreApplication::applicationPid()));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime); settings.setValue("volume", source);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        int asked = 0;
        QTimer answer;
        connect(&answer, &QTimer::timeout, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            if (box->windowTitle() != "Stop the prefix?") { box->accept(); return; }
            ++asked; QVERIFY(box->text().contains("everything running in this prefix"));
            if (asked == 2) { // only the "no" row: a launch while the import is deciding starts nothing
                launchSelected(window);
                QVERIFY(window.statusBar()->currentMessage().contains("Wait for the import"));
                for (const char *check : {"Verify prefix", "Repair prefix"}) {
                    window.statusBar()->clearMessage(); window.findChild<QPushButton *>(check)->click();
                    QVERIFY(window.statusBar()->currentMessage().contains("before verifying or repairing"));
                }
            }
            box->button(confirm ? QMessageBox::Yes : QMessageBox::No)->click();
        });
        answer.start(20);
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        QTRY_COMPARE_WITH_TIMEOUT(asked, 1, 5000);
        if (confirm) {
            QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), 5000);
            QVERIFY(QFileInfo::exists(prefix + "/stopped")); QVERIFY(QFileInfo::exists(prefix + "/usr/lib/fixture.dylib"));
            return;
        }
        QTRY_VERIFY(window.statusBar()->currentMessage().contains("Nothing was imported"));
        for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
        QTRY_COMPARE_WITH_TIMEOUT(asked, 2, 5000);
        QVERIFY(!QFileInfo::exists(prefix + "/stopped")); QVERIFY(!QFileInfo::exists(prefix + "/usr/lib/fixture.dylib"));
        QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
    }
    void importDiagnoseRetry_data() {
        QTest::addColumn<bool>("retrySuccess");
        QTest::addColumn<bool>("missingLibrary");
        QTest::addColumn<bool>("wrapperStaysRunning");
        QTest::addColumn<bool>("prefixChanges");
        QTest::newRow("workaround-succeeds") << true << false << false << false;
        QTest::newRow("workaround-still-fails") << false << false << false << false;
        QTest::newRow("missing-library-workaround") << true << true << false << false;
        QTest::newRow("loader-error-before-wrapper-exit") << true << true << true << false;
        QTest::newRow("prefix-changes-during-import") << true << true << false << true;
    }
    void importDiagnoseRetry() {
        QFETCH(bool, retrySuccess);
        QFETCH(bool, missingLibrary);
        QFETCH(bool, wrapperStaysRunning);
        QFETCH(bool, prefixChanges);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        QString app = volume + "/System/Applications/Test.app";
        QVERIFY(QDir().mkpath(app + "/Contents/MacOS"));
        QVERIFY(QDir().mkpath(volume + "/usr/lib"));
        QVERIFY(QDir().mkpath(prefix));
        QFile plist(app + "/Contents/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly));
        plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Test</string></dict></plist>"); plist.close();
        QFile executable(app + "/Contents/MacOS/Test"); QVERIFY(executable.open(QIODevice::WriteOnly)); executable.write("fixture"); executable.close();
        QFile library(volume + "/usr/lib/libExample.dylib"); QVERIFY(library.open(QIODevice::WriteOnly)); library.write("fixture"); library.close();
        QString fakePath = temporary.path() + "/fake-darling";
        QFile fake(fakePath); QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write("#!/bin/sh\nif [ -f \"$DPREFIX/usr/lib/libExample.dylib\" ]; then echo launched; exit 0; fi\n"
                   "printf 'Symbol not found: _Example\\n  Referenced from: /Applications/Test.app/Contents/MacOS/Test\\n  Expected in: /usr/lib/libExample.dylib\\n'\nexit 1\n");
        if (!retrySuccess) { fake.resize(0); fake.seek(0); fake.write("#!/bin/sh\nif [ -f \"$DPREFIX/usr/lib/libExample.dylib\" ]; then echo unrelated failure; exit 2; fi\n"
            "printf 'Symbol not found: _Example\\n  Referenced from: /Applications/Test.app/Contents/MacOS/Test\\n  Expected in: /usr/lib/libExample.dylib\\n'\nexit 1\n"); }
        if (missingLibrary) {
            fake.resize(0); fake.seek(0);
            fake.write("#!/bin/sh\nif [ -f \"$DPREFIX/usr/lib/libExample.dylib\" ]; then echo launched; exit 0; fi\nprintf 'Library not loaded: /usr/lib/libExample.dylib\\n  Referenced from: /Applications/Test.app/Contents/MacOS/Test\\n  Reason: image not found\\n'\nexit 1\n");
        }
        if (wrapperStaysRunning) {
            fake.resize(0); fake.seek(0);
            fake.write("#!/bin/sh\nif [ \"$1\" = shutdown ]; then touch \"$DPREFIX/stopped\"; exit 0; fi\nif [ -f \"$DPREFIX/usr/lib/libExample.dylib\" ]; then echo launched; exit 0; fi\nprintf 'Library not loaded: /usr/lib/libExample.dylib\\n  Referenced from: /Applications/Test.app/Contents/MacOS/Test\\n'\nsleep 0.3; printf '  Reason: image not found\\n'\nwhile [ ! -f \"$DPREFIX/stopped\" ]; do sleep 0.05; done\nexit 1\n");
        }
        fake.close(); QVERIFY(QFile::setPermissions(fakePath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        Window window({}, false, [volume] { return QList<SourceMount>{{volume, "/dev/synthetic", "fuse", true}}; }); window.show();
        window.findChild<QLineEdit *>("volumeField")->setText(volume);
        window.findChild<QLineEdit *>("prefixField")->setText(prefix);
        window.findChild<QLineEdit *>("darlingField")->setText(fakePath);
        window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) box->accept();
        });
        dismiss.start(20);
        window.findChild<QPushButton *>("Scan volume")->click();
        auto *available = window.findChild<QListWidget *>("availableApps");
        QTRY_COMPARE_WITH_TIMEOUT(available->count(), 1, 5000);
        available->item(0)->setSelected(true);
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        QMimeData mime; mime.setData("application/x-darling-app-bundles", QJsonDocument(QJsonArray{"System/Applications/Test.app"}).toJson());
        QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(apps->viewport(), &enter); QVERIFY(enter.isAccepted());
        QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(apps->viewport(), &drop); QVERIFY(drop.isAccepted());
        QTRY_COMPARE_WITH_TIMEOUT(apps->count(), 1, 5000);
        QCOMPARE(apps->item(0)->data(Qt::UserRole).toString(), "Applications/Test.app");
        apps->setCurrentRow(0);
        QTest::mouseClick(apps->viewport(), Qt::LeftButton, Qt::NoModifier, apps->contentRect(apps->model()->index(0, 0)).center());
        LauncherTroubleshooting::saveRecoveryChoices({false, false, false, false, {}});
        int confirmations = 0;
        QTimer confirmation;
        connect(&confirmation, &QTimer::timeout, [&] {
            if (auto *dialog = window.findChild<LaunchChoicesDialog *>("launchChoicesDialog")) {
                ++confirmations;
                dialog->findChild<QCheckBox *>("rememberLaunchChoices")->setChecked(true);
                dialog->accept();
            }
        }); confirmation.start(20);
        QTest::mouseDClick(apps->viewport(), Qt::LeftButton, Qt::NoModifier, apps->contentRect(apps->model()->index(0, 0)).center());
        confirmation.stop(); QCOMPARE(confirmations, 1); QVERIFY(LauncherTroubleshooting::recoveryChoices().remember);
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Test.app").contains(missingLibrary ? "Needs libExample.dylib" : "Missing _Example"), 5000);
        QVERIFY(!window.findChild<QWidget *>("contributionPanel"));
        QTRY_VERIFY(window.findChild<TroubleshootingDialog *>("troubleshootingDialog"));
        auto *popup = window.findChild<TroubleshootingDialog *>("troubleshootingDialog"); QVERIFY(popup->isVisible());
        QCOMPARE(window.findChildren<TroubleshootingDialog *>().size(), 1);
        QVERIFY(popup->findChild<QLabel *>("dependencySummary")->text().contains("libExample.dylib"));
        QVERIFY(!popup->findChild<QTextEdit *>("troubleshootingData")->isVisible()); popup->findChild<QPushButton *>("showDependencyDetails")->click();
        QVERIFY(popup->findChild<QTextEdit *>("troubleshootingData")->isVisible()); QVERIFY(popup->findChild<QTextEdit *>("troubleshootingData")->toPlainText().contains("Example"));
        // BackgroundFix reads the report by these names; its own test starts from a copy written by hand.
        const QJsonObject told = QJsonDocument::fromJson(popup->findChild<QTextEdit *>("troubleshootingData")->toPlainText().toUtf8()).object();
        const QMap<QString, QString> wanted{{"bundle", "Applications/Test.app"}, {"executable", "Test"}, {"prefix", prefix}, {"launcher", fakePath},
            {"missingLibrary", "/usr/lib/libExample.dylib"}, {"missingSymbol", missingLibrary ? QString() : QString("_Example")}};
        for (auto it = wanted.begin(); it != wanted.end(); ++it)
            QVERIFY2(told.value(it.key()).toString() == it.value() && told.contains(it.key()), qPrintable(it.key() + ": " + told.value(it.key()).toString()));
        QVERIFY(!popup->findChild<QCheckBox *>("importDependencyOption")->isChecked()); QVERIFY(!popup->findChild<QCheckBox *>("reportIssueOption")->isChecked()); QVERIFY(!popup->findChild<QCheckBox *>("aiFixOption")->isChecked());
        auto requestImport = [&] { if (auto *current = window.findChild<TroubleshootingDialog *>("troubleshootingDialog")) { current->findChild<QCheckBox *>("importDependencyOption")->setChecked(true); current->findChild<QPushButton *>("runDependencyActions")->click(); } };
        if (wrapperStaysRunning) {
            QVERIFY(!popup->findChild<QCheckBox *>("importDependencyOption")->isEnabled()); QVERIFY(!QFileInfo::exists(prefix + "/usr/lib/libExample.dylib"));
            popup->findChild<QPushButton *>("stopDependencyPrefix")->click();
            QTRY_VERIFY(QFileInfo::exists(prefix + "/stopped"));
        }
        // The status appears while the launch still runs, and an import is refused until it has exited.
        QTRY_VERIFY(popup->findChild<QCheckBox *>("importDependencyOption")->isEnabled());
        QVERIFY(QFile::rename(volume + "/usr/lib/libExample.dylib", volume + "/usr/lib/temporarily-unavailable"));
        requestImport();
        QCOMPARE(window.findChild<QProgressBar *>()->maximum(), 0); QVERIFY(window.findChild<QProgressBar *>()->isVisible());
        QTRY_VERIFY(window.statusBar()->currentMessage().contains("Library import failed:"));
        const QString importError = popup->findChild<QLabel *>("dependencyOutcome")->text();
        window.findChild<QPushButton *>("Detect mounted macOS volumes")->click();
        QCOMPARE(popup->findChild<QLabel *>("dependencyOutcome")->text(), importError);
        window.findChild<QDialog *>("settingsDialog")->hide();
        QVERIFY(!window.findChild<QWidget *>("contributionPanel"));
        QVERIFY(QFile::rename(volume + "/usr/lib/temporarily-unavailable", volume + "/usr/lib/libExample.dylib"));
        if (prefixChanges) {
            const QString other = temporary.path() + "/other-prefix"; QVERIFY(QDir().mkpath(other));
            auto *pool = QThreadPool::globalInstance(); pool->waitForDone(); const int maximum = pool->maxThreadCount(); pool->setMaxThreadCount(1);
            QSemaphore started, release;
            auto blocked = QtConcurrent::run([&] { started.release(); release.acquire(); });
            auto unblock = qScopeGuard([&] { release.release(); blocked.waitForFinished(); pool->setMaxThreadCount(maximum); });
            QVERIFY(started.tryAcquire(1, 2000));
            requestImport();
            window.close(); QVERIFY(window.isVisible());
            window.findChild<QLineEdit *>("prefixField")->setText(other);
            release.release(); blocked.waitForFinished();
            QTRY_VERIFY(window.statusBar()->currentMessage().contains("Select that prefix to retry."));
            QVERIFY(!QFileInfo::exists(other + "/usr/lib/libExample.dylib"));
            QVERIFY(LauncherCore::loadCatalog(other).isEmpty());
            window.findChild<QLineEdit *>("prefixField")->setText(prefix);
            window.findChild<QPushButton *>("Scan volume")->click(); apps->setCurrentRow(0);
            launchSelected(window);
        } else requestImport();
        QTRY_COMPARE_WITH_TIMEOUT(apps->status("Applications/Test.app"), retrySuccess ? QString("Exited successfully") : QString("Exited 2"), 5000);
        QVERIFY(QFileInfo::exists(prefix + "/usr/lib/libExample.dylib"));
        auto catalog = LauncherCore::loadCatalog(prefix);
        QCOMPARE(catalog.value("apps").toArray().first().toObject().value("chain").toArray().size(), 1);
        QCOMPARE(catalog.value("apps").toArray().first().toObject().value("chain").toArray().first().toObject().value("sourceLibrary").toString(), volume + "/usr/lib/libExample.dylib");
        if (retrySuccess) QVERIFY(window.statusBar()->currentMessage().contains("succeeded after importing macOS libraries"));
        window.findChild<QPushButton *>("Troubleshoot failed app…")->click(); popup = window.findChild<TroubleshootingDialog *>("troubleshootingDialog"); QVERIFY(popup);
        QString explanation = popup->findChild<QLabel *>("dependencyOutcome")->text(); QVERIFY(explanation.contains("Copied macOS libraries"));
        if (auto *option = popup->findChild<QCheckBox *>("importDependencyOption")) QVERIFY(!option->isEnabled());
        popup->reviewIssue(); auto *issueBody = popup->findChild<QTextEdit *>("issueBody"); QVERIFY(issueBody);
        QVERIFY(issueBody->toPlainText().contains(missingLibrary ? "Library not loaded: /usr/lib/libExample.dylib" : "Symbol not found: _Example"));
        popup->findChild<QDialog *>("issueApprovalDialog")->reject();
        auto savedApps = catalog.value("apps").toArray(); auto savedApp = savedApps.first().toObject();
        savedApp.insert("chain", QJsonArray{}); savedApps[0] = savedApp; catalog.insert("apps", savedApps);
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, catalog, &error));
        window.findChild<QPushButton *>("Scan volume")->click(); apps->setCurrentRow(0);
        launchSelected(window);
        QTRY_COMPARE_WITH_TIMEOUT(apps->status("Applications/Test.app"), retrySuccess ? QString("Exited successfully") : QString("Exited 2"), 5000);
        QVERIFY(!window.findChild<QWidget *>("contributionPanel"));
        QVERIFY(!window.findChild<QTextEdit *>("failureLog"));
        auto *trash = window.findChild<TrashTarget *>("appTrash"); QVERIFY(trash);
        QMimeData removed; removed.setData("application/x-darling-imported-bundles", QJsonDocument(QJsonArray{"Applications/Test.app"}).toJson());
        QDragEnterEvent trashEnter(QPoint(10, 10), Qt::CopyAction, &removed, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(trash, &trashEnter); QVERIFY(trashEnter.isAccepted());
        QDropEvent trashDrop(QPointF(10, 10), Qt::CopyAction, &removed, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(trash, &trashDrop); QVERIFY(trashDrop.isAccepted());
        QCOMPARE(apps->count(), 0); QVERIFY(QFileInfo::exists(volume + "/System/Applications/Test.app"));
        QVERIFY(window.findChild<QPushButton *>("undoTrash")->isVisible()); window.findChild<QPushButton *>("undoTrash")->click(); QCOMPARE(apps->count(), 1);
        QVERIFY(QFileInfo::exists(prefix + "/Applications/Test.app"));
    }
    void oneAuthorizationGuiAndCloseGuard() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly));
        lsblk.write("#!/bin/sh\nprintf '%s' '{\"blockdevices\":[{\"path\":\"/dev/synthetic\",\"type\":\"part\",\"subsystems\":\"block:scsi:pci\",\"fstype\":\"apfs\",\"mountpoints\":[]}]}'\n"); lsblk.close();
        QVERIFY(lsblk.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        // The launcher runs the fixed LAUNCHER_PYTHON, never a PATH lookup; this test build points it at a fake.
        QVERIFY(QDir().mkpath(QFileInfo(LAUNCHER_PYTHON).absolutePath()));
        QFile::remove(LAUNCHER_PYTHON); QFile fakePython(LAUNCHER_PYTHON); QVERIFY(fakePython.open(QIODevice::WriteOnly));
        fakePython.write("#!/bin/sh\nprintf x >> \"$LAUNCHER_TEST_AUTH_COUNTER\"\n/usr/bin/sleep 1\nprintf '%s\\n' '{\"event\":\"progress\",\"message\":\"One batch authorized\"}'\nexit 0\n"); fakePython.close();
        QVERIFY(fakePython.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner|QFile::ReadOther|QFile::ExeOther));
        QByteArray originalPath = qgetenv("PATH"), oldCounter = qgetenv("LAUNCHER_TEST_AUTH_COUNTER");
        auto restore = qScopeGuard([=] { qputenv("PATH", originalPath); qputenv("LAUNCHER_TEST_AUTH_COUNTER", oldCounter); });
        qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath); qputenv("LAUNCHER_TEST_AUTH_COUNTER", (temporary.path() + "/count").toUtf8());
        Window window({}, true); window.show();
        QTRY_VERIFY(window.findChild<MountDialog *>() && window.findChild<MountDialog *>()->isMounting());
        auto *dialog = window.findChild<MountDialog *>();
        dialog->reject(); QVERIFY(dialog->isVisible()); window.close(); QVERIFY(window.isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->isMounting(), 5000);
        QFile count(temporary.path() + "/count"); QVERIFY(count.open(QIODevice::ReadOnly)); QCOMPARE(count.readAll(), QByteArray("x"));
        QVERIFY(dialog->findChild<QTextEdit *>("mountOutput")->toPlainText().contains("One batch authorized"));
        dialog->reject(); QVERIFY(!dialog->isVisible()); window.close(); QVERIFY(!window.isVisible());
    }
    // Both report their end through the event loop, so they are still busy until the test runs it.
    void closeIsRefusedWhileAFixIsVerified() {
        QTemporaryDir temporary; isolateSettings(temporary);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        // Options that are refused before anything is started.
        auto *panel = new FixVerifyPanel({}, {}, &window);
        panel->findChild<QPushButton *>("startFixVerify")->click();
        QVERIFY(panel->isRunning());
        window.close();
        QVERIFY(window.isVisible());
        QVERIFY2(window.statusBar()->currentMessage().contains("being verified"), qPrintable(window.statusBar()->currentMessage()));
        QTRY_VERIFY(!panel->isRunning());
        window.close();
        QVERIFY(!window.isVisible());
    }
    void closeIsRefusedWhileADraftPrIsBusy() {
        QTemporaryDir temporary; isolateSettings(temporary);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        // The gh of initTestCase fails, so preparing ends at the account and reads nothing else.
        auto *pr = new DraftPrDialog({"darlinghq/fixture", "fix/abc", "title", "body", {}, "base", {}}, {}, &window);
        pr->findChild<QPushButton *>("prepareDraftPr")->click();
        QVERIFY(pr->isBusy());
        window.close();
        QVERIFY(window.isVisible());
        QVERIFY2(window.statusBar()->currentMessage().contains("draft PR"), qPrintable(window.statusBar()->currentMessage()));
        QTRY_VERIFY_WITH_TIMEOUT(!pr->isBusy(), 30000);
        QVERIFY2(pr->findChild<QLabel *>("draftPrStatus")->text().contains("Cannot read your GitHub account"), qPrintable(pr->findChild<QLabel *>("draftPrStatus")->text()));
        window.close();
        QVERIFY(!window.isVisible());
    }
    void wholeDiskNeverAsksForAuthorization() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear();
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly));
        lsblk.write("#!/bin/sh\nprintf '%s' '{\"blockdevices\":[{\"path\":\"/dev/synthetic\",\"type\":\"disk\",\"subsystems\":\"block:scsi:usb:pci\",\"fstype\":\"apfs\",\"mountpoints\":[]}]}'\n"); lsblk.close();
        QVERIFY(lsblk.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QVERIFY(QDir().mkpath(QFileInfo(LAUNCHER_PYTHON).absolutePath()));
        QFile::remove(LAUNCHER_PYTHON); QFile fakePython(LAUNCHER_PYTHON); QVERIFY(fakePython.open(QIODevice::WriteOnly));
        fakePython.write("#!/bin/sh\nexit 0\n"); fakePython.close();
        QVERIFY(fakePython.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner|QFile::ReadOther|QFile::ExeOther));
        const QByteArray originalPath = qgetenv("PATH"); auto restore = qScopeGuard([originalPath] { qputenv("PATH", originalPath); });
        qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath);
        Window window({}, false, [] { return QList<SourceMount>(); }); window.show();
        window.findChild<QPushButton *>("Mount macOS source…")->click();
        auto *dialog = window.findChild<MountDialog *>(); QVERIFY(dialog);
        auto *partitions = dialog->findChild<QComboBox *>("mountPartitions"); QTRY_COMPARE(partitions->count(), 2); partitions->setCurrentIndex(1);
        auto *output = dialog->findChild<QTextEdit *>("mountOutput");
        auto *cryptex = dialog->findChild<QPushButton *>("mountCryptexOs"); QVERIFY(cryptex->isEnabled()); cryptex->click();
        QVERIFY2(output->toPlainText().contains("needs a partition"), qPrintable(output->toPlainText()));
        dialog->findChild<QPushButton *>("mountAllVolumes")->click();
        QVERIFY(output->toPlainText().contains("Mount all takes partitions only"));
        // Both refusals come before any helper is started.
        QVERIFY(!output->toPlainText().contains("Waiting for")); QVERIFY(!dialog->isMounting());
    }
    void explicitMountBatchStartup() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QFile lsblk(temporary.path() + "/lsblk"); QVERIFY(lsblk.open(QIODevice::WriteOnly));
        lsblk.write("#!/bin/sh\nprintf '%s' '{\"blockdevices\":[]}'\n"); lsblk.close();
        QVERIFY(lsblk.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QByteArray originalPath = qgetenv("PATH"); auto restore = qScopeGuard([originalPath] { qputenv("PATH", originalPath); });
        qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath);
        Window window({}, true); window.show();
        QTRY_VERIFY(window.findChild<MountDialog *>() != nullptr);
        auto *dialog = window.findChild<MountDialog *>();
        QTRY_VERIFY(dialog->findChild<QTextEdit *>("mountOutput")->toPlainText().contains("No macOS partitions detected"));
        QVERIFY(window.findChild<QDialog *>("settingsDialog")->isVisible());
    }
    void firstRunStartsSetupAutomaticallyAndQueuesDroppedApps() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings settings("cristim", "darling-launcher"); settings.clear();
        qputenv("HOME", (temporary.path() + "/managed home").toUtf8()); const QString data = temporary.path() + "/managed home/.darling-launcher";
        const QString volume = temporary.path() + "/volume", app = volume + "/Applications/Fixture.app";
        QVERIFY(QDir().mkpath(app + "/Contents/MacOS"));
        QFile plist(app + "/Contents/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly)); plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Fixture</string></dict></plist>"); plist.close();
        QFile executable(app + "/Contents/MacOS/Fixture"); QVERIFY(executable.open(QIODevice::WriteOnly)); executable.write("fixture"); executable.close();
        QFile git(temporary.path() + "/git"); QVERIFY(git.open(QIODevice::WriteOnly)); git.write("#!/bin/sh\nif [ \"$1\" = clone ]; then /usr/bin/sleep 0.5; /usr/bin/mkdir -p \"$5\"; exit 0; fi\nexit 1\n"); git.close(); QVERIFY(git.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); }); qputenv("PATH", temporary.path().toUtf8() + ':' + path);
        Window window(QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py", false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("darlingField")->clear(); window.findChild<QLineEdit *>("runtimeRootField")->clear(); window.findChild<QLineEdit *>("volumeField")->setText(volume);
        window.offerRuntimeSetup();
        auto *banner = window.findChild<QWidget *>("setupBanner"); QVERIFY(banner && banner->isVisible()); QVERIFY(window.findChild<QLabel *>("setupStatus")->text().contains("hide this window"));
        auto *builder = window.findChild<PrefixDialog *>(); QVERIFY(builder); QVERIFY(builder->isBusy()); QVERIFY(!builder->isVisible());
        QCOMPARE(builder->findChild<QLabel *>("prefixBuilderSource")->text(), data + "/sources/vibedarling");
        const QString workspace = builder->findChild<QLabel *>("prefixBuilderWorkspace")->text(); QVERIFY(workspace.startsWith(data + "/workspaces/"));
        auto *apps = window.findChild<ImportedBrowser *>("importedApps");
        QMimeData mime; mime.setUrls({QUrl::fromLocalFile(app)});
        QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &enter);
        QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier); QApplication::sendEvent(apps->viewport(), &drop); QVERIFY(drop.isAccepted());
        QCOMPARE(apps->count(), 1); QVERIFY(!(apps->item(0)->flags() & Qt::ItemIsEnabled)); QCOMPARE(apps->status("Applications/Fixture.app"), "Waiting for Darling");
        QTRY_COMPARE_WITH_TIMEOUT(window.findChild<QLineEdit *>("prefixField")->text(), workspace + "/prefix", 8000);
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), workspace + "/build/src/startup/darling"); QCOMPARE(window.findChild<QLineEdit *>("runtimeRootField")->text(), workspace + "/image/usr/local");
        QVERIFY(!banner->isVisible()); QVERIFY(!builder->isVisible()); QVERIFY(!builder->isBusy());
        QTRY_VERIFY_WITH_TIMEOUT(apps->count() == 1 && (apps->item(0)->flags() & Qt::ItemIsEnabled), 8000); QVERIFY(QFileInfo(workspace + "/prefix").isDir());
    }
    void existingCheckoutAndPrefixAreAdopted() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear();
        const QString checkout = temporary.path() + "/darling", existingPrefix = temporary.path() + "/my prefix";
        QVERIFY(QDir().mkpath(checkout + "/build/src/startup")); QVERIFY(QDir().mkpath(checkout + "/image/usr/local/libexec/darling/private/etc")); QVERIFY(QDir().mkpath(existingPrefix));
        QFile launcher(checkout + "/build/src/startup/darling"); QVERIFY(launcher.open(QIODevice::WriteOnly)); launcher.close(); QVERIFY(launcher.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("darlingField")->clear(); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        window.findChild<QPushButton *>("setupSelectRuntime")->click(); auto *existing = window.findChild<QDialog *>("existingDarling"); QVERIFY(existing && existing->isVisible());
        existing->findChild<QLineEdit *>("existingCheckout")->setText(temporary.path() + "/missing"); existing->findChild<QPushButton *>("useExistingDarling")->click();
        QVERIFY(existing->findChild<QLabel *>("existingMessage")->text().contains("No built Darling")); QVERIFY(window.findChild<QLineEdit *>("darlingField")->text().isEmpty());
        existing->findChild<QLineEdit *>("existingCheckout")->setText(checkout); existing->findChild<QLineEdit *>("existingPrefix")->setText(existingPrefix); existing->findChild<QPushButton *>("useExistingDarling")->click();
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), checkout + "/build/src/startup/darling"); QCOMPARE(window.findChild<QLineEdit *>("runtimeRootField")->text(), checkout + "/image/usr/local"); QCOMPARE(window.findChild<QLineEdit *>("prefixField")->text(), existingPrefix);
    }
    void bundledBuilderNeedsNoExternalScript() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings settings("cristim", "darling-launcher"); settings.clear(); qputenv("HOME", temporary.path().toUtf8());
        PrefixDialog builder({}, {}, nullptr);
        const QString script = QDir(temporary.path() + "/.darling-launcher/tools").entryInfoList({"all-vibedarling-pr-prefix-*.py"}).value(0).absoluteFilePath(); QVERIFY(script.startsWith(temporary.path() + "/.darling-launcher/tools/")); QFile file(script); QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex()), QString("6b8f5cff62e23637cbcaaeddbc2eac961d77604da88b35b906ce0a1e90326939"));
        QProcess process; process.start(QStandardPaths::findExecutable("python3"), {script, "--help"}); QVERIFY(process.waitForFinished(3000)); QCOMPARE(process.exitCode(), 0); QVERIFY(process.readAllStandardOutput().contains("resolve-nested"));
        QCOMPARE(builder.findChild<QLabel *>("prefixBuilderSource")->text(), temporary.path() + "/.darling-launcher/sources/vibedarling");
    }

    void cloneThenBuildAndDeploy() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString fakeGit = temporary.path() + "/git";
        QFile git(fakeGit); QVERIFY(git.open(QIODevice::WriteOnly));
        git.write("#!/bin/sh\nif [ \"$1\" = clone ]; then mkdir -p \"$5\"; echo cloned fixture; exit 0; fi\nif [ \"$3\" = pull ]; then echo updated >> \"$HOME/pulls\"; exit 0; fi\nexit 1\n"); git.close();
        QVERIFY(git.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QByteArray originalPath = qgetenv("PATH"); auto restore = qScopeGuard([originalPath] { qputenv("PATH", originalPath); }); qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath);
        Window window(QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py"); window.show();
        window.findChild<QLineEdit *>("volumeField")->clear();
        window.findChild<QPushButton *>("Create prefix")->click();
        auto *dialog = window.findChild<PrefixDialog *>(); QVERIFY(dialog);
        QString source = QDir::homePath() + "/.darling-launcher/sources/vibedarling", workspace = dialog->findChild<QLabel *>("prefixBuilderWorkspace")->text();
        dialog->findChild<QPushButton *>("buildPrefix")->click();
        QTRY_COMPARE_WITH_TIMEOUT(window.findChild<QLineEdit *>("prefixField")->text(), workspace + "/prefix", 5000);
        QVERIFY(QFileInfo(source).isDir()); QCOMPARE(window.findChild<QLineEdit *>("runtimeRootField")->text(), workspace + "/image/usr/local");
        QVERIFY(!QFileInfo::exists(QDir::homePath() + "/pulls"));
        window.findChild<QPushButton *>("Create prefix")->click(); dialog = window.findChild<PrefixDialog *>(); dialog->findChild<QPushButton *>("buildPrefix")->click();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(QDir::homePath() + "/pulls"), 5000);
        qputenv("PATH", originalPath);
    }
    void prefixBuilderRuntimeSelection() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString source = QDir::homePath() + "/.darling-launcher/sources/vibedarling"; QVERIFY(QDir().mkpath(source));
        QFile git(temporary.path() + "/git"); QVERIFY(git.open(QIODevice::WriteOnly)); git.write("#!/bin/sh\nexit 0\n"); git.close(); QVERIFY(git.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QByteArray originalPath = qgetenv("PATH"); auto restore = qScopeGuard([originalPath] { qputenv("PATH", originalPath); }); qputenv("PATH", temporary.path().toUtf8() + ':' + originalPath);
        Window window(QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py"); window.show();
        window.findChild<QLineEdit *>("volumeField")->clear();
        window.findChild<QPushButton *>("Create prefix")->click();
        auto *dialog = window.findChild<PrefixDialog *>(); QVERIFY(dialog);
        const QString workspace = dialog->findChild<QLabel *>("prefixBuilderWorkspace")->text();
        dialog->findChild<QPushButton *>("buildPrefix")->click();
        QTRY_COMPARE_WITH_TIMEOUT(window.findChild<QLineEdit *>("prefixField")->text(), workspace + "/prefix", 5000);
        QCOMPARE(window.findChild<QLineEdit *>("runtimeRootField")->text(), workspace + "/image/usr/local");
        QCOMPARE(window.findChild<QLineEdit *>("darlingField")->text(), workspace + "/build/src/startup/darling");
        window.findChild<QPushButton *>("Initialize selected prefix")->click();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(workspace + "/prefix/runtime-used.txt"), 5000);
        QFile used(workspace + "/prefix/runtime-used.txt"); QVERIFY(used.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromLocal8Bit(used.readAll()).trimmed(), workspace + "/image/usr/local");
        QTRY_VERIFY_WITH_TIMEOUT([&window] {
            for (auto *process : window.findChildren<QProcess *>()) if (process->state() != QProcess::NotRunning) return false;
            return true;
        }(), 5000);
    }
    void prefixMaintenanceButtons_data() { QTest::addColumn<bool>("repair"); QTest::addColumn<bool>("healthy"); QTest::newRow("verify-healthy") << false << true; QTest::newRow("verify-broken") << false << false; QTest::newRow("repair-healthy") << true << true; }
    void prefixMaintenanceButtons() {
        QFETCH(bool, repair); QFETCH(bool, healthy);
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings settings("cristim", "darling-launcher"); settings.clear();
        const QString prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling"; QVERIFY(QDir().mkpath(prefix));
        QFile fake(runtime); QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write(QByteArray("#!/bin/sh\ncase \"$1 $2\" in 'exec /usr/bin/uname') echo ") + (healthy ? "Darwin" : "Linux") + QByteArray(";; 'exec /bin/echo') echo launcher-check;; 'exec /bin/ls') echo \"$3\";; shutdown*) touch \"$DPREFIX/stopped\";; esac\nexit 0\n"));
        fake.close(); QVERIFY(fake.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        settings.setValue("prefix", prefix);
        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show(); window.findChild<QLineEdit *>("darlingField")->setText(runtime); window.findChild<QLineEdit *>("runtimeRootField")->clear();
        for (const char *name : {"Verify prefix", "Repair prefix", "Darling runtime…", "Stop selected prefix processes"}) { auto *button = window.findChild<QPushButton *>(name); QVERIFY(button); QVERIFY(button->isVisible()); QVERIFY(!button->toolTip().isEmpty()); }
        window.findChild<QPushButton *>(repair ? "Repair prefix" : "Verify prefix")->click();
        QMessageBox *box = nullptr; QTRY_VERIFY((box = window.findChild<QMessageBox *>("maintenanceResult")));
        QCOMPARE(box->icon(), healthy ? QMessageBox::Information : QMessageBox::Warning);
        QVERIFY(box->detailedText().contains(healthy ? "OK      System reports Darwin" : "FAILED  System reports Darwin"));
        QCOMPARE(QFileInfo::exists(prefix + "/stopped"), repair);
        box->accept();
    }
    void anImportStartedWhileRepairAsksStopsTheRepair() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(source + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        auto put = [](const QString &path, const QByteArray &data) { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data); };
        put(source + "/usr/share/langid/langid.inv", "inv");
        put(runtime, "#!/bin/sh\nif [ \"$1\" = shutdown ]; then touch \"$DPREFIX/stopped\"; exit 0; fi\nsleep 2\n");
        QVERIFY(QFile::setPermissions(runtime, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}}}}}, &error));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime); settings.setValue("volume", source);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        QSemaphore hold;
        const auto real = PrefixState::systemProcFs();
        PrefixState::systemProcFs().socketMayBeLive = [&](const QString &) { // the import's worker waits here
            if (QThread::currentThread() != qApp->thread()) hold.tryAcquire(1, 10000);
            return false;
        };
        const auto restore = qScopeGuard([&] { hold.release(10); QThreadPool::globalInstance()->waitForDone(); PrefixState::systemProcFs() = real; });
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        auto *apps = window.findChild<ImportedBrowser *>("importedApps"); apps->setCurrentRow(0); launchSelected(window);
        bool asked = false;
        QTimer answer;
        connect(&answer, &QTimer::timeout, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || asked || !box->button(QMessageBox::Yes)) return;
            asked = true;
            for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(20);
        window.findChild<QPushButton *>("Repair prefix")->click();
        QVERIFY(asked);
        QVERIFY2(window.statusBar()->currentMessage().contains("before verifying or repairing"), qPrintable(window.statusBar()->currentMessage()));
        QVERIFY(!QFileInfo::exists(prefix + "/stopped"));
        hold.release(10);
        QTRY_VERIFY_WITH_TIMEOUT(apps->status("Applications/Fixture.app").contains("Exited"), 8000);
    }
    void noImportStartsDuringAPrefixCheck() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        const QString source = temporary.path() + "/source", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/darling";
        QVERIFY(QDir().mkpath(source + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        auto put = [](const QString &path, const QByteArray &data) { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data); };
        put(source + "/usr/share/langid/langid.inv", "inv");
        put(runtime, "#!/bin/sh\nsleep 0.3\n");
        QVERIFY(QFile::setPermissions(runtime, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", prefix); settings.setValue("darling", runtime); settings.setValue("volume", source);
        Window window({}, false, [source] { return QList<SourceMount>{{source, "/dev/synthetic", "fuse", true}}; }); window.show(); window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        window.findChild<QPushButton *>("Verify prefix")->click();
        for (auto *button : window.findChildren<QPushButton *>()) if (button->text() == "Import language data") button->click();
        QVERIFY2(window.statusBar()->currentMessage().contains("Wait for the prefix check"), qPrintable(window.statusBar()->currentMessage()));
        QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
        QMessageBox *box = nullptr; QTRY_VERIFY_WITH_TIMEOUT((box = window.findChild<QMessageBox *>("maintenanceResult")), 10000);
        box->accept();
    }
    void closeDuringLaunch() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        qputenv("XDG_CONFIG_HOME", (temporary.path() + "/config").toUtf8()); QSettings("cristim", "darling-launcher").clear(); QSettings("cristim", "darling-launcher").setValue("recovery/remember", true);
        QString prefix = temporary.path() + "/prefix"; QVERIFY(QDir().mkpath(prefix));
        QString fakePath = temporary.path() + "/fake-darling";
        QFile fake(fakePath); QVERIFY(fake.open(QIODevice::WriteOnly)); fake.write("#!/bin/sh\nexec /usr/bin/sleep 5\n"); fake.close();
        QVERIFY(QFile::setPermissions(fakePath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, {{"apps", QJsonArray{QJsonObject{{"name", "Test"}, {"bundle", "Applications/Test.app"}, {"executable", "Test"}}}}}, &error));
        auto *window = new Window; window->show();
        window->findChild<QLineEdit *>("volumeField")->setText(temporary.path());
        window->findChild<QLineEdit *>("prefixField")->setText(prefix);
        window->findChild<QLineEdit *>("darlingField")->setText(fakePath);
        window->findChild<QLineEdit *>("runtimeRootField")->clear();
        window->findChild<QPushButton *>("Scan volume")->click();
        window->findChild<ImportedBrowser *>("importedApps")->setCurrentRow(0);
        launchSelected(window);
        QTRY_VERIFY_WITH_TIMEOUT(!window->findChildren<QProcess *>().isEmpty() && window->findChildren<QProcess *>().first()->state() == QProcess::Running, 5000);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("QProcess: Destroyed while process .* is still running\\."));
        delete window;
    }
    void importSystemResourcesDialogChecklistAndAddPath() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString configHome = temporary.path() + "/config", volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        qputenv("XDG_CONFIG_HOME", configHome.toUtf8());
        QSettings("cristim", "darling-launcher").clear();
        QVERIFY(QDir().mkpath(volume) && QDir().mkpath(prefix));
        auto writeFile = [](const QString &path, const QByteArray &data) {
            if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
            QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        QVERIFY(writeFile(volume + "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Info.plist", "<plist/>"));
        QVERIFY(writeFile(volume + "/Library/Apple/Listed/data.txt", "listed"));
        QVERIFY(writeFile(volume + "/Library/Apple/Extra&One/data.txt", "ampersand"));
        const QString listFile = configHome + "/darling-launcher/system-resources.txt";
        QVERIFY(writeFile(listFile, "/System/Library/CoreServices/SystemAppearance.bundle\n/Library/Apple/Listed/data.txt\n"));

        Window window({}, false, [] { return QList<SourceMount>{}; }); window.show();
        window.findChild<QLineEdit *>("volumeField")->setText(volume);
        window.findChild<QLineEdit *>("prefixField")->setText(prefix);

        // First open: verify deduped checklist, invalid/duplicate/valid Add path..., then uncheck everything to hit the empty-selection guard.
        QString invalidWarning; int initialBoxes = 0; bool ampBoxOk = false;
        QTimer::singleShot(0, &window, [&] {
            auto *dialog = window.findChild<QDialog *>("systemResourcesDialog");
            QVERIFY(dialog);
            initialBoxes = dialog->findChildren<QCheckBox *>().size();
            auto *addEdit = dialog->findChild<QLineEdit *>("addSystemResourcePath");
            auto *addBtn = dialog->findChild<QPushButton *>("addSystemResourceButton");
            QVERIFY(addEdit && addBtn);

            QTimer::singleShot(0, dialog, [&] {
                for (auto *w : QApplication::topLevelWidgets()) {
                    if (auto *box = qobject_cast<QMessageBox *>(w)) { invalidWarning = box->text(); box->accept(); break; }
                }
            });
            addEdit->setText("/etc/bad/path");
            addBtn->click();
            QCOMPARE(dialog->findChildren<QCheckBox *>().size(), initialBoxes);

            // Built-in duplicate must not append to listFile or add a checkbox.
            addEdit->setText("/System/Library/CoreServices/SystemAppearance.bundle");
            addBtn->click();
            QCOMPARE(dialog->findChildren<QCheckBox *>().size(), initialBoxes);

            // Valid path with '&' escapes mnemonic in checkbox label and persists to listFile.
            addEdit->setText("/Library/Apple/Extra&One/data.txt");
            addBtn->click();
            const auto boxes = dialog->findChildren<QCheckBox *>();
            QCOMPARE(boxes.size(), initialBoxes + 1);
            ampBoxOk = boxes.last()->property("resource").toString() == "/Library/Apple/Extra&One/data.txt"
                && boxes.last()->text() == "/Library/Apple/Extra&&One/data.txt";
            for (auto *box : boxes) box->setChecked(false);
            dialog->accept();
        });
        window.findChild<QLineEdit *>("runtimeRootField")->setText(bareRuntime());
        window.findChild<QPushButton *>("Import system resources")->click();
        QCOMPARE(initialBoxes, 4); // 3 built-ins + /Library/Apple/Listed/data.txt (SystemAppearance in listFile was deduped)
        QVERIFY2(invalidWarning.contains("Allowed roots"), qPrintable(invalidWarning));
        QVERIFY(ampBoxOk);
        QCOMPARE(window.statusBar()->currentMessage(), QString("No system resource was selected."));
        QFile savedList(listFile); QVERIFY(savedList.open(QIODevice::ReadOnly));
        const QByteArray savedBytes = savedList.readAll();
        QCOMPARE(savedBytes.count("/System/Library/CoreServices/SystemAppearance.bundle"), 1);
        QVERIFY(savedBytes.contains("/Library/Apple/Extra&One/data.txt\n"));

        // Second open: keep only SystemAppearance and Extra&One checked, confirm import, and verify only those two are copied.
        QTimer::singleShot(0, &window, [&] {
            auto *dialog = window.findChild<QDialog *>("systemResourcesDialog");
            QVERIFY(dialog);
            for (auto *box : dialog->findChildren<QCheckBox *>()) {
                const QString res = box->property("resource").toString();
                box->setChecked(res == "SystemAppearance" || res == "/Library/Apple/Extra&One/data.txt");
            }
            dialog->accept();
        });
        QTimer *confirmWatcher = new QTimer(&window);
        confirmWatcher->setInterval(20);
        QObject::connect(confirmWatcher, &QTimer::timeout, &window, [&] {
            for (auto *box : window.findChildren<QMessageBox *>()) {
                if (box->isVisible() && box->windowTitle() == "Import system resources") {
                    confirmWatcher->stop();
                    box->button(QMessageBox::Yes)->click();
                }
            }
        });
        confirmWatcher->start();
        window.findChild<QPushButton *>("Import system resources")->click();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(prefix + "/Library/Apple/Extra&One/data.txt"), 5000);
        confirmWatcher->stop();
        QVERIFY(QFileInfo::exists(prefix + "/System/Library/CoreServices/SystemAppearance.bundle/Contents/Info.plist"));
        QVERIFY(!QFileInfo::exists(prefix + "/Library/Apple/Listed/data.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(window.statusBar()->currentMessage().contains("Copied 2 system resource files"), 5000);
    }
};
QTEST_MAIN(GuiTest)
#include "gui_test.moc"
