// SPDX-License-Identifier: GPL-3.0-or-later
#include "troubleshooting.h"
#include <QCheckBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QTemporaryDir>
#include <QtTest>

namespace {
// The fake agent does what TROUBLESHOOTING.json asks and never leaves the sandbox it is started in.
const char *const kAgent = R"PY(#!/usr/bin/python3
import json, sys, time
sys.stdin.read()
mode = json.load(open("TROUBLESHOOTING.json")).get("mode", "done")
print("started", flush=True)
if mode == "cancel": time.sleep(60)
sys.exit({"oom": 123, "timeout": 124, "fail": 3}.get(mode, 0))
)PY";
// A dummy login that lasts until 2100.
const char *const kCredential = "{\"claudeAiOauth\": {\"refreshToken\": \"long-lived\", \"expiresAt\": 4102444800000}}";

bool put(const QString &path, const QByteArray &data, bool executable = false) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) return false;
    file.close();
    return !executable || file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}
bool git(const QString &dir, const QStringList &args) {
    QProcess p;
    p.setWorkingDirectory(dir);
    p.start("git", QStringList{"-c", "user.name=t", "-c", "user.email=t@example.invalid"} + args);
    return p.waitForFinished() && p.exitCode() == 0;
}
}

class BackgroundFixTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> root;
    QString base, data;
    QByteArray path = qgetenv("PATH");
private slots:
    void init() {
        // Not under /tmp: the sandbox mounts its own there.
        root = std::make_unique<QTemporaryDir>(QCoreApplication::applicationDirPath() + "/backgroundfix-XXXXXX");
        QVERIFY(root->isValid());
        base = QFileInfo(root->path()).canonicalFilePath();
        data = base + "/home/.darling-launcher";
        qputenv("HOME", (base + "/home").toUtf8());
        qputenv("XDG_RUNTIME_DIR", (base + "/runtime").toUtf8());
        QVERIFY(QDir().mkpath(base + "/runtime"));
        qputenv("PATH", (base + "/bin").toUtf8() + ":/usr/bin");
        QVERIFY(put(base + "/bin/claude", kAgent, true));
        QVERIFY(put(base + "/bin/gh", "#!/bin/sh\n[ \"$1\" = search ] && { echo \"$*\" >> '" + base.toUtf8() + "/searches'; echo '[]'; }\nexit 0\n", true));
        QVERIFY(put(base + "/home/.claude/.credentials.json", kCredential));
        // The launcher's clean clone, made from a local repository so that nothing uses the network.
        QVERIFY(put(base + "/upstream/a.txt", "one\n"));
        QVERIFY(git(base + "/upstream", {"init", "-q"}) && git(base + "/upstream", {"add", "."}) && git(base + "/upstream", {"commit", "-qm", "base"}));
        QVERIFY(QDir().mkpath(data + "/clean") && git(base, {"clone", "-q", base + "/upstream", data + "/clean/fixture"}));
        const QString off = BackgroundFix::unavailable();
        if (!off.isEmpty() && qEnvironmentVariableIsSet("LAUNCHER_SKIP_BWRAP_TESTS")) QSKIP(qPrintable(off));
        QVERIFY2(off.isEmpty(), qPrintable(off));
    }
    void cleanup() { qputenv("PATH", path); }

    void eachEndingHasItsOwnMessage_data() {
        QTest::addColumn<QString>("mode"); QTest::addColumn<QString>("message");
        QTest::newRow("done") << "done" << "Not verified, no PR offered.";
        QTest::newRow("out-of-memory") << "oom" << "ran out of memory";
        QTest::newRow("timeout") << "timeout" << "timed out";
        QTest::newRow("failed") << "fail" << "failed (exit 3)";
        QTest::newRow("cancel") << "cancel" << "cancelled";
    }
    void eachEndingHasItsOwnMessage() {
        QFETCH(QString, mode); QFETCH(QString, message);
        BackgroundFix job({"claude", "darlinghq/fixture", {{"mode", mode}}}, nullptr);
        QSignalSpy finished(&job, &BackgroundFix::finished);
        job.start();
        QVERIFY(job.isRunning());
        if (mode == "cancel") {
            auto log = [&] { QFile f(job.workspace() + "/AGENT.log"); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
            QTRY_VERIFY2_WITH_TIMEOUT(log().contains("started"), log().constData(), 30000);
            job.stop();
        }
        QVERIFY(finished.wait(40000));
        const QString said = finished.first().first().toString();
        QVERIFY2(said.contains(message), qPrintable(said));
        QCOMPARE(said.contains("No patch was taken"), mode != "done");
        QVERIFY(!job.isRunning());
        QVERIFY(job.workspace().startsWith(data + "/source-fixes/fix-"));
    }

    void theRepositoryIsConfirmedAndSearchedBeforeTheAgentStarts() {
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}});
        dialog.show();
        dialog.findChild<QCheckBox *>("backgroundAgent")->setChecked(true);
        dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true);
        dialog.findChild<QPushButton *>("startFixAgent")->click();
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        QVERIFY(box);
        QTest::qWait(200);
        QVERIFY(!dialog.findChild<BackgroundFix *>() && !QFileInfo::exists(data + "/source-fixes") && !QFileInfo::exists(base + "/searches"));
        auto *repo = box->findChild<QLineEdit *>("fixRepository");
        repo->setText("someone/else");
        QVERIFY(!box->findChild<QPushButton *>("startSandboxedFix")->isEnabled());
        repo->setText("darlinghq/fixture");
        box->findChild<QPushButton *>("startSandboxedFix")->click();
        QTRY_VERIFY(dialog.findChild<BackgroundFix *>());
        QVERIFY(QFileInfo::exists(base + "/searches"));
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2_WITH_TIMEOUT(status->text().contains("no PR offered"), qPrintable(status->text()), 40000);
    }

    void opencodeIsRefusedWithTheReason() {
        QVERIFY(put(base + "/bin/opencode", "#!/bin/sh\n", true));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}});
        dialog.chooseActions(false, false, true, "opencode");
        QVERIFY(!dialog.findChild<QDialog *>("fixConfirmDialog"));
        QVERIFY(dialog.findChild<QLabel *>("troubleshootingStatus")->text().contains("database"));
    }
};
QTEST_MAIN(BackgroundFixTest)
#include "backgroundfix_test.moc"
