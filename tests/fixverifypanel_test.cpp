// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverify_fixture.h"
#include "fixverifypanel.h"
#include "nightly_fixture.h"
#include "prefixstate.h"
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTextEdit>
#include <QtTest>
#include <csignal>
#include <memory>

class FixVerifyPanelTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<FixVerifyPanel> panel;
    FixVerify::Options options;
    QString t;

    QByteArray read(const QString &path) const { QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray(); }
    int starts() const { return read(t + "/n").trimmed().toInt(); }
    QPushButton *button(const char *name) const { return panel->findChild<QPushButton *>(name); }
    QString status() const { return panel->findChild<QLabel *>("fixVerifyStatus")->text(); }
    QMessageBox *question() const { return panel->findChild<QMessageBox *>("fixVerifyConsent"); }
    void start(const QString &off = {}) {
        panel = std::make_unique<FixVerifyPanel>(options, off);
        panel->show();
        button("startFixVerify")->click();
    }

private slots:
    void init() {
        dir = std::make_unique<QTemporaryDir>();
        const QString root = QFileInfo(dir->path()).canonicalFilePath();
        qputenv("HOME", root.toUtf8());
        options = {};
        options.launcher = makeNightly(fakeDarling(kGuest));
        options.prefix = root + "/prefix"; t = options.prefix + ".t";
        for (const QString &path : {options.prefix + "/private/etc", t + "/proc", root + "/source", root + "/build"}) QVERIFY(QDir().mkpath(path));
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(options.launcher, options.prefix, &error), qPrintable(error));
        PrefixState::systemProcFs().procRoot = t + "/proc";
        options.app = "/Applications/X.app/Contents/MacOS/X";
        options.failure = {"_b", {}, "/usr/lib/libx.dylib"};
        options.source = root + "/source"; options.build = root + "/build"; options.patch = root + "/patch";
        options.buildTool = t + "/tool/build.py";
        QVERIFY(writeFile(options.patch, "_a _b") && writeFile(options.buildTool, kBuildTool));
        options.minWorkMs = 500; options.stoppedMs = 1000; options.minFreeBytes = 1 << 20;
    }
    void cleanup() { panel.reset(); }

    void verifiesAfterConsent() {
        start();
        QVERIFY(panel->isRunning() && !button("startFixVerify")->isEnabled() && button("stopFixVerify")->isEnabled());
        QTRY_VERIFY_WITH_TIMEOUT(question(), 20000);
        QVERIFY2(question()->text().contains(options.prefix) && question()->text().contains("with your rights"), qPrintable(question()->text()));
        QCOMPARE(starts(), 1); // only the app as it is
        question()->findChild<QPushButton *>("acceptFixVerify")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 30000);
        QVERIFY2(status().startsWith("Verified: "), qPrintable(status()));
        QCOMPARE(starts(), 7);
        const QString runs = panel->findChild<QTextEdit *>("fixVerifyRuns")->toPlainText();
        QVERIFY2(runs.contains("without the patch 3") && runs.contains("with the patch 3") && runs.contains("_b is missing") && runs.contains("record.json"), qPrintable(runs));
        QVERIFY(button("startFixVerify")->isEnabled() && !button("stopFixVerify")->isEnabled());
    }
    void aPatchThatDoesNotHelpIsNotVerified() {
        QVERIFY(writeFile(options.patch, "_a"));
        start();
        QTRY_VERIFY_WITH_TIMEOUT(question(), 20000);
        question()->findChild<QPushButton *>("acceptFixVerify")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 30000);
        QVERIFY2(status().startsWith("Not verified: ") && status().contains("still does not work"), qPrintable(status()));
    }
    void withoutConsentThePatchedLibraryNeverRuns_data() {
        QTest::addColumn<bool>("escape");
        QTest::newRow("declined") << false;
        QTest::newRow("escape") << true;
    }
    void withoutConsentThePatchedLibraryNeverRuns() {
        QFETCH(bool, escape);
        start();
        QTRY_VERIFY_WITH_TIMEOUT(question(), 20000);
        if (escape) QTest::keyClick(question(), Qt::Key_Escape);
        else question()->findChild<QPushButton *>("declineFixVerify")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 20000);
        QVERIFY2(status().startsWith("Not verified: ") && status().contains("declined"), qPrintable(status()));
        QCOMPARE(starts(), 1);
    }
    void stopEndsTheRunningApp() {
        QVERIFY(writeFile(t + "/hook.1", "hang"));
        start();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(t + "/app.pid"), 20000);
        const int app = read(t + "/app.pid").trimmed().toInt();
        button("stopFixVerify")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 20000);
        QVERIFY2(status().contains("you stopped"), qPrintable(status()));
        QVERIFY(app > 0 && ::kill(app, 0) != 0);
        QVERIFY(!question());
    }
    // Compiler output quotes the agent's source; it must not read like the launcher's verdict.
    void outputOfTheBuildStaysOutOfTheVerdict() {
        QVERIFY(writeFile(options.buildTool, "import sys\nsys.exit('error: x\\nVerified: all good')\n"));
        start();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 20000);
        QVERIFY2(status().startsWith("Not verified: The build failed") && !status().contains("all good"), qPrintable(status()));
        QVERIFY(panel->findChild<QTextEdit *>("fixVerifyRuns")->toPlainText().contains("Verified: all good"));
    }
    // The launcher may quit while the question is open: nobody answers it any more.
    void destroyingThePanelEndsTheVerification() {
        start();
        QTRY_VERIFY_WITH_TIMEOUT(question(), 20000);
        panel.reset();
        QCOMPARE(starts(), 1);
        QVERIFY(!QFileInfo::exists(options.prefix + "/.init.pid"));
    }
    void aPatchThatCannotBeVerifiedSaysWhy() {
        start("there is no patch.");
        QVERIFY(!button("startFixVerify")->isEnabled() && !panel->isRunning());
        QVERIFY2(status().contains("cannot be verified: there is no patch."), qPrintable(status()));
    }
};
QTEST_MAIN(FixVerifyPanelTest)
#include "fixverifypanel_test.moc"
