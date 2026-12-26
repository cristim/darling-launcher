// SPDX-License-Identifier: GPL-3.0-or-later
// The App Store inside the launcher's window: a fake tool, a local store and a synthetic .ipa.
#include "appbrowser.h"
#include "appstoredialog.h"
#include "core.h"
#include "prefixstate.h"
#include "store_fixture.h"
#include "troubleshooting.h"
#include "window.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSettings>
#include <QStatusBar>
#include <QTextEdit>
#include <QTreeWidget>

struct Launcher : StoreFixture {
    std::unique_ptr<Window> window;
    const QString darling = dir.filePath("darling");
    QByteArray shutdown; // what the fake darling does first
    std::function<void()> unpacked;
    void open(const QString &selected) {
        put(darling, "#!/bin/sh\n" + shutdown + "\nrm -f \"$DPREFIX/.init.pid\"\n");
        QFile(darling).setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QSettings settings("cristim", "darling-launcher");
        settings.clear();
        settings.setValue("prefix", selected);
        settings.setValue("darling", darling);
        window = std::make_unique<Window>(QString(), false, [] { return QList<SourceMount>{}; });
        window->show();
        window->findChild<QLineEdit *>("runtimeRootField")->setText(runtime);
        window->appStoreOptions = [this](StoreOptions &o) { o = options(); o.unpacked = unpacked; };
    }
    QPushButton *button() const { return window->findChild<QPushButton *>("openAppStore"); }
    AppStoreDialog *dialog() const { return window->findChild<AppStoreDialog *>(); }
    // Opens the App Store, finds the app and confirms the Get.
    void get() {
        button()->click();
        QTRY_VERIFY(dialog()->findChild<QPushButton *>("storeCheck")->isEnabled());
        dialog()->findChild<QLineEdit *>("storeTerm")->setText("name");
        dialog()->findChild<QPushButton *>("storeSearch")->click();
        auto *table = dialog()->findChild<QTreeWidget *>("storeResults");
        QTRY_COMPARE(table->topLevelItemCount(), 1);
        table->setCurrentItem(table->topLevelItem(0));
        dialog()->findChild<QPushButton *>("storeInstall")->click();
        dialog()->findChild<QMessageBox *>("storeConfirm")->button(QMessageBox::Yes)->click();
    }
    void answerCancel(QMessageBox::StandardButton with) {
        QTimer::singleShot(100, window.get(), [this, with] {
            window->findChild<QMessageBox *>("storeCancelAsk")->button(with)->click();
        });
    }
};

class AppStoreWindowTest : public QObject {
    Q_OBJECT
    QTemporaryDir bin;
private slots:
    void initTestCase() {
        // No test may reach the developer's gh.
        QVERIFY(put(bin.filePath("gh"), "#!/bin/sh\nexit 1\n"));
        QFile(bin.filePath("gh")).setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("PATH", bin.path().toUtf8() + ':' + qgetenv("PATH"));
    }
    void theButtonSaysWhyItIsOff() {
        Launcher l;
        l.open(l.dir.filePath("none"));
        QVERIFY(!l.button()->isEnabled());
        QVERIFY(l.button()->text().contains("no prefix yet"));
        QVERIFY(l.button()->toolTip().contains("Create or select a prefix"));
        l.window->findChild<QLineEdit *>("prefixField")->setText(l.prefix);
        QVERIFY(l.button()->isEnabled());
    }
    void anInstalledAppSaysWhyItDoesNotStart() {
        Launcher l;
        l.on("download", "while [ ! -e \"$0.go\" ]; do sleep 0.05; done\ncp \"$0.ipa\" \"$folder/a.ipa\"; "
                         "echo \"{\\\"output\\\":\\\"$folder/a.ipa\\\",\\\"success\\\":true}\"");
        l.open(l.prefix);
        l.get();
        QTRY_VERIFY(l.calls().contains("\ndownload"));
        // While it runs, the window's imports wait.
        for (auto *button : l.window->findChildren<QPushButton *>())
            if (button->text() == "Import language data") button->click();
        QCOMPARE(l.window->statusBar()->currentMessage(), QString("An import is already in progress."));
        QVERIFY(put(l.tool + ".go", ""));
        auto *apps = l.window->findChild<ImportedBrowser *>("importedApps");
        QTRY_COMPARE_WITH_TIMEOUT(apps->count(), 1, 20000);
        l.dialog()->reject(); // nothing runs: no question
        QVERIFY(!l.dialog()->isVisible());
        emit apps->itemDoubleClicked(apps->item(0));
        auto *box = l.window->findChild<QMessageBox *>("blockedApp");
        QVERIFY(box);
        QVERIFY2(box->text().contains("could not be checked"), qPrintable(box->text()));
        box->close();
    }
    void aMissingReceiptIsSaidAndNotRepaired_data() {
        QTest::addColumn<bool>("fromStore"); QTest::addColumn<int>("status"); QTest::addColumn<bool>("receipt"); QTest::addColumn<bool>("symbol");
        QTest::newRow("App Store app, 173") << true << 173 << true << false;
        QTest::newRow("a missing symbol, then 173") << true << 173 << true << true;
        QTest::newRow("App Store app, another failure") << true << 1 << false << false;
        QTest::newRow("other app, 173") << false << 173 << false << false;
    }
    void aMissingReceiptIsSaidAndNotRepaired() {
        QFETCH(bool, fromStore); QFETCH(int, status); QFETCH(bool, receipt); QFETCH(bool, symbol);
        Launcher l;
        QVERIFY(QDir().mkpath(l.prefix + "/Applications/A.app/Contents/MacOS"));
        QJsonObject record{{"name", "A"}, {"bundle", "Applications/A.app"}, {"executable", "A"}};
        if (fromStore) record.insert("origin", "app-store");
        QString error;
        QVERIFY(LauncherCore::saveCatalog(l.prefix, QJsonObject{{"apps", QJsonArray{record}}}, &error));
        // The report is read while the app runs, so its popup is up before the status is known.
        const QByteArray report = symbol ? "sleep 0.2; printf 'Symbol not found: _Gone\\n  Referenced from: /Applications/A.app\\n"
                                           "  Expected in: /usr/lib/x.dylib\\n'; sleep 0.5; " : "";
        l.shutdown = "[ \"$1\" = exec ] && { " + report + "exit " + QByteArray::number(status) + "; }";
        l.open(l.prefix);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        auto *apps = l.window->findChild<ImportedBrowser *>("importedApps");
        QTRY_COMPARE(apps->count(), 1);
        emit apps->itemDoubleClicked(apps->item(0));
        const QString key = "Applications/A.app";
        if (receipt) {
            QTRY_VERIFY(l.window->findChild<QMessageBox *>("noReceipt"));
            QCOMPARE(l.window->findChild<QMessageBox *>("noReceipt")->text(), noReceiptText("A"));
            QCOMPARE(apps->status(key), QString("No App Store receipt"));
            QTest::qWait(200); // a recovery popup would open from a timer
            l.window->findChild<QPushButton *>("Troubleshoot failed app…")->click(); // no failure mark: opens nothing
            QVERIFY(!l.window->findChild<TroubleshootingDialog *>());
        } else {
            QTRY_VERIFY(l.window->findChild<TroubleshootingDialog *>());
            QCOMPARE(apps->status(key), "Exited " + QString::number(status));
            const auto *data = l.window->findChild<TroubleshootingDialog *>()->findChild<QTextEdit *>("troubleshootingData");
            QCOMPARE(data->toPlainText().contains("\"origin\": \"app-store\""), fromStore);
            QVERIFY(!l.window->findChild<QMessageBox *>("noReceipt"));
        }
    }
    void aStartedAppDoesNotSeeTheLaunchersTokens() {
        qputenv("GH_TOKEN", "not-for-apps");
        const auto unset = qScopeGuard([] { qunsetenv("GH_TOKEN"); });
        Launcher l;
        QVERIFY(QDir().mkpath(l.prefix + "/Applications/A.app/Contents/MacOS"));
        const QJsonObject record{{"name", "A"}, {"bundle", "Applications/A.app"}, {"executable", "A"}};
        QString error;
        QVERIFY(LauncherCore::saveCatalog(l.prefix, QJsonObject{{"apps", QJsonArray{record}}}, &error));
        const QString seen = l.dir.filePath("environment");
        l.shutdown = "[ \"$1\" = exec ] && { env > '" + seen.toUtf8() + ".part'; mv '" + seen.toUtf8() + ".part' '" + seen.toUtf8() + "'; }";
        l.open(l.prefix);
        LauncherTroubleshooting::saveRecoveryChoices({true, false, false, true, {}});
        auto *apps = l.window->findChild<ImportedBrowser *>("importedApps");
        QTRY_COMPARE(apps->count(), 1);
        emit apps->itemDoubleClicked(apps->item(0));
        QTRY_VERIFY(QFile::exists(seen));
        QFile file(seen);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray environment = file.readAll();
        QVERIFY(environment.contains("DPREFIX=" + l.prefix.toUtf8()));
        QVERIFY2(!environment.contains("GH_TOKEN") && !environment.contains("not-for-apps"), "the app was given the token");
    }
    void closingWhileItRunsAsksFirst() {
        Launcher l;
        l.on("download", "exec sleep 60");
        l.open(l.prefix);
        l.get();
        QTRY_VERIFY(l.calls().contains("\ndownload"));
        l.answerCancel(QMessageBox::No);
        l.dialog()->reject();
        QVERIFY(l.dialog()->isVisible());
        l.answerCancel(QMessageBox::No);
        QVERIFY(!l.window->close());
        QVERIFY(l.window->isVisible());
        QCOMPARE(l.downloads().size(), 1);
        l.answerCancel(QMessageBox::Yes);
        QVERIFY(l.window->close());
        QCOMPARE(l.downloads(), QStringList());
    }
    void aCloseDuringAnImportIsAskedOnce() {
        QSemaphore reached, release; // outlive the window, which waits for the importer
        Launcher l;
        l.unpacked = [&] { reached.release(); release.acquire(); };
        const auto unblock = qScopeGuard([&] { release.release(); });
        l.open(l.prefix);
        l.get();
        QTRY_COMPARE_WITH_TIMEOUT(reached.available(), 1, 20000);
        l.answerCancel(QMessageBox::Yes);
        l.dialog()->reject();
        QVERIFY(l.dialog()->isVisible()); // the import ends a little later
        int asked = 0;
        QTimer::singleShot(100, l.window.get(), [&] {
            if (auto *box = l.window->findChild<QMessageBox *>("storeCancelAsk")) { ++asked; box->button(QMessageBox::No)->click(); }
        });
        l.dialog()->reject();
        QTest::qWait(200);
        QCOMPARE(asked, 0);
        release.release();
        QTRY_VERIFY(!l.dialog()->isVisible());
    }
    void anOperationThatEndsUnderTheQuestion() {
        Launcher l;
        l.on("download", "while [ ! -e \"$0.go\" ]; do sleep 0.05; done\ncp \"$0.ipa\" \"$folder/a.ipa\"; "
                         "echo \"{\\\"output\\\":\\\"$folder/a.ipa\\\",\\\"success\\\":true}\"");
        l.open(l.prefix);
        l.get();
        QTRY_VERIFY(l.calls().contains("\ndownload"));
        int second = 0;
        QTimer::singleShot(100, l.window.get(), [&] {
            QPointer<QMessageBox> first = l.window->findChild<QMessageBox *>("storeCancelAsk");
            QVERIFY(first);
            // A check that fails here must not leave the question open: its loop would never end.
            const auto answered = qScopeGuard([&] { if (first && first->isVisible()) first->button(QMessageBox::No)->click(); });
            QTimer::singleShot(100, l.window.get(), [&] {
                const auto boxes = l.window->findChildren<QMessageBox *>("storeCancelAsk");
                if (boxes.size() > 1) { ++second; boxes.last()->button(QMessageBox::No)->click(); }
            });
            QVERIFY(!l.dialog()->close()); // asks nothing while the question is open
            QVERIFY(put(l.tool + ".go", ""));
            auto *check = l.dialog()->findChild<QPushButton *>("storeCheck");
            QTRY_VERIFY_WITH_TIMEOUT(check->isEnabled(), 20000); // the install ended under the question
            l.on("auth", "exec sleep 60");
            check->click(); // something new, which the answer must leave alone
            first->button(QMessageBox::Yes)->click();
        });
        l.dialog()->reject();
        QCOMPARE(second, 0);
        QVERIFY(l.dialog()->isVisible());
        QVERIFY(!l.dialog()->findChild<QPushButton *>("storeCheck")->isEnabled());
    }
    void oldDownloadsGoWhenTheLauncherStarts_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("download") << ".store-download-old";
        QTest::newRow("unpacked") << ".ipaimport-old";
    }
    void oldDownloadsGoWhenTheLauncherStarts() {
        QFETCH(QString, name);
        Launcher l;
        const QString left = l.dir.filePath(name);
        QVERIFY(put(left + "/a.ipa", "x"));
        const timespec old[2] = {{1000, 0}, {1000, 0}};
        QCOMPARE(::utimensat(AT_FDCWD, QFile::encodeName(left).constData(), old, 0), 0);
        l.open(l.prefix);
        QTRY_VERIFY(!QFileInfo::exists(left));
        QVERIFY(!l.dialog());
    }
    void theCountryIsKept() {
        Launcher l;
        l.open(l.prefix);
        l.button()->click();
        auto *country = l.dialog()->findChild<QLineEdit *>("storeCountry");
        QCOMPARE(country->text().size(), 2);
        country->setText("DE");
        QTRY_VERIFY(l.dialog()->findChild<QPushButton *>("storeCheck")->isEnabled());
        l.dialog()->findChild<QPushButton *>("storeSearch")->click();
        l.dialog()->reject();
        l.button()->click(); // a new window, the closed one goes
        QCOMPARE(l.window->findChildren<AppStoreDialog *>().size(), 1);
        QCOMPARE(l.dialog()->findChild<QLineEdit *>("storeCountry")->text(), QString("de"));
    }
    void aRunningPrefixIsStoppedFirst_data() {
        QTest::addColumn<bool>("stop"); QTest::addColumn<bool>("cancel");
        QTest::newRow("declined") << false << false;
        QTest::newRow("stopped") << true << false;
        QTest::newRow("cancelled while stopping") << true << true;
    }
    void aRunningPrefixIsStoppedFirst() {
        QFETCH(bool, stop); QFETCH(bool, cancel);
        Launcher l;
        if (cancel) l.shutdown = "while [ ! -e \"$0.go\" ]; do sleep 0.05; done";
        const QString proc = l.dir.filePath("proc") + "/999999999";
        put(l.prefix + "/.init.pid", "999999999");
        put(proc + "/stat", "999999999 (darlingserver) S 1 0 0");
        put(proc + "/cmdline", "darlingserver");
        QVERIFY(QFile::link("/usr/libexec/darling/bin/darlingserver", proc + "/exe"));
        const auto real = PrefixState::systemProcFs();
        PrefixState::systemProcFs().procRoot = l.dir.filePath("proc");
        const auto restore = qScopeGuard([&] { PrefixState::systemProcFs() = real; });
        l.open(l.prefix);
        QTimer answer;
        QString question;
        bool overTheStore = false;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || box->windowTitle() != "Stop the prefix?") return;
            question = box->text();
            overTheStore = box->parentWidget() == l.dialog();
            box->button(stop ? QMessageBox::Yes : QMessageBox::No)->click();
        });
        answer.start(20);
        l.get();
        QVERIFY(overTheStore);
        QVERIFY(question.contains("Importing or installing needs") && question.contains("Stop it and continue?"));
        if (cancel) {
            l.dialog()->findChild<QPushButton *>("storeCancel")->click();
            QVERIFY(put(l.darling + ".go", ""));
            QTRY_COMPARE(l.window->statusBar()->currentMessage(), QString("The prefix was stopped."));
            QVERIFY(!l.calls().contains("\npurchase"));
        } else if (stop) {
            QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(l.prefix + "/Applications/A.app/A"), 20000);
        } else {
            QTRY_VERIFY(l.dialog()->findChild<QPushButton *>("storeCheck")->isEnabled());
            QVERIFY(!l.calls().contains("\npurchase"));
            QCOMPARE(l.requests, 1); // the search alone
            QVERIFY(l.window->statusBar()->currentMessage().startsWith("Nothing was imported or installed: "));
        }
    }
};
QTEST_MAIN(AppStoreWindowTest)
#include "appstorewindow_test.moc"
