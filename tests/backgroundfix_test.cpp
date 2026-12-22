// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverifypanel.h"
#include "nightlyruntime.h"
#include "troubleshooting.h"
#include <QCheckBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QTextEdit>
#include <QThreadPool>
#include <QTemporaryDir>
#include <QtTest>

namespace {
// The fake agent does what TROUBLESHOOTING.json asks and never leaves the sandbox it is started in.
const char *const kAgent = R"PY(#!/usr/bin/python3
import json, os, sys, time
asked = sys.stdin.read()
open("ASKED", "w").write(asked)
mode = json.load(open("TROUBLESHOOTING.json")).get("mode", "done")
print("started", flush=True)
def put(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f: f.write(text)
    os.chmod(path, mode)
if mode in ("done", "config", "pointer", "attributes"):
    put("source/a.txt", "changed\n")
    put("proposal.json", json.dumps({"title": "fixture: repair\nNot verified\u202e", "body": "unproven"}))
# Settings that would run a command of the agent's if git ran in this folder outside the sandbox.
if mode in ("config", "pointer", "attributes"):
    plant = os.path.abspath("plant.sh")
    put(plant, "#!/bin/sh\ntouch '%s'\ncat\n" % json.load(open("TROUBLESHOOTING.json"))["marker"], 0o755)
    put("source/.git/hooks/post-index-change", open(plant).read(), 0o755)
    put("source/.git/config", '[core]\nrepositoryformatversion=0\nfsmonitor=%s\n[filter "evil"]\nclean=%s\n' % (plant, plant))
    put("source/.git/info/attributes", "* filter=evil\n")
if mode == "attributes": put("source/.gitattributes", "* filter=evil\n")
if mode == "pointer":
    os.rename("source/.git", "elsewhere.git")
    put("source/.git", "gitdir: %s\n" % os.path.abspath("elsewhere.git"))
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
    void cleanup() { QThreadPool::globalInstance()->waitForDone(); qputenv("PATH", path); } // a queued search must not find the real gh

    void eachEndingHasItsOwnMessage_data() {
        QTest::addColumn<QString>("mode"); QTest::addColumn<QString>("message");
        QTest::newRow("done") << "done" << "Not verified, no PR offered.";
        QTest::newRow("planted-config") << "config" << "Not verified, no PR offered.";
        QTest::newRow("planted-git-pointer") << "pointer" << "Not verified, no PR offered.";
        QTest::newRow("planted-gitattributes") << "attributes" << "patch was refused";
        QTest::newRow("out-of-memory") << "oom" << "ran out of memory";
        QTest::newRow("timeout") << "timeout" << "timed out";
        QTest::newRow("failed") << "fail" << "failed (exit 3)";
        QTest::newRow("cancel") << "cancel" << "cancelled";
    }
    void eachEndingHasItsOwnMessage() {
        QFETCH(QString, mode); QFETCH(QString, message);
        QWidget owner;
        BackgroundFix job({"claude", "darlinghq/fixture", {{"mode", mode}, {"marker", base + "/planted-ran"}}}, &owner);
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
        const bool patched = message.startsWith("Not verified");
        QCOMPARE(said.contains("No patch was taken"), !patched);
        QVERIFY2(!QFileInfo::exists(base + "/planted-ran"), "a command planted by the agent ran");
        QCOMPARE(owner.findChild<QDialog *>("fixResultDialog") != nullptr, patched);
        if (patched) {
            const QString shown = owner.findChild<QTextEdit *>("fixResult")->toPlainText();
            QVERIFY2(shown.contains("+changed") && shown.contains("Left out of the patch") && shown.contains("fixture: repair<U+000A>Not verified<U+202E>"), qPrintable(shown));
            QVERIFY(!owner.findChild<QPushButton *>("startFixVerify")->isEnabled());
            const QString off = owner.findChild<QLabel *>("fixVerifyStatus")->text();
            QVERIFY2(off.contains("only a fix for a missing symbol"), qPrintable(off));
            const QString saved = data + "/fixes/" + QFileInfo(job.workspace()).fileName() + ".patch";
            QFile patch(saved);
            QVERIFY(patch.open(QIODevice::ReadOnly));
            const QByteArray kept = patch.readAll();
            QVERIFY(kept.contains("+changed"));
            // A file changed after the harvest changes nothing that was kept.
            QVERIFY(put(job.workspace() + "/source/a.txt", "later\n"));
            QVERIFY(patch.seek(0));
            QCOMPARE(patch.readAll(), kept);
        }
        QVERIFY(!job.isRunning());
        QVERIFY(job.workspace().startsWith(data + "/source-fixes/fix-"));
    }

    void theRepositoryIsConfirmedAndSearchedBeforeTheAgentStarts() {
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.findChild<QCheckBox *>("backgroundAgent")->setChecked(true);
        dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true);
        dialog.findChild<QPushButton *>("startFixAgent")->click();
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        QTest::qWait(200);
        QVERIFY(!dialog.findChild<BackgroundFix *>() && !QFileInfo::exists(data + "/source-fixes") && !QFileInfo::exists(base + "/searches"));
        const QString shown = box->findChild<QTextEdit *>("fixData")->toPlainText();
        QVERIFY(shown.contains("_FixtureSymbol"));
        QString said;
        for (const auto *label : box->findChildren<QLabel *>()) said += label->text();
        QVERIFY2(said.contains("30 minutes") && said.contains("submodules are not included"), qPrintable(said));
        // What the popup learns after the question was asked is not sent.
        dialog.updateDiagnostic(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_Later"}}, false, false);
        auto *repo = box->findChild<QLineEdit *>("fixRepository");
        repo->setText("someone/else");
        QVERIFY(!box->findChild<QPushButton *>("startSandboxedFix")->isEnabled());
        repo->setText("darlinghq/fixture");
        box->findChild<QPushButton *>("startSandboxedFix")->click();
        QTRY_VERIFY(dialog.findChild<BackgroundFix *>());
        auto *job = dialog.findChild<BackgroundFix *>();
        QTRY_VERIFY_WITH_TIMEOUT(!job->workspace().isEmpty(), 20000);
        QFile sent(job->workspace() + "/TROUBLESHOOTING.json");
        QVERIFY(sent.open(QIODevice::ReadOnly));
        const QByteArray bytes = sent.readAll();
        QVERIFY(bytes.contains("_FixtureSymbol") && !bytes.contains("_Later"));
        QFile searches(base + "/searches");
        QVERIFY(searches.open(QIODevice::ReadOnly));
        QVERIFY(searches.readAll().contains("_FixtureSymbol"));
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2_WITH_TIMEOUT(status->text().contains("no PR offered"), qPrintable(status->text()), 40000);
    }

    // What is shown is what is sent: the commit of the nightly's tree, or the newest one and the reason.
    void theConfirmationShowsTheBaseAndTheInstructions() {
        const QString id = "nightly-20261220-0123456789", nightly = data + "/runtimes/" + id;
        const QString launcher = NightlyRuntime::launcherPath(nightly);
        QVERIFY(QDir().mkpath(nightly + "/opt/darling/libexec/darling/private/etc"));
        for (const QString &program : {launcher, nightly + "/opt/darling/bin/darlingserver"})
            QVERIFY(put(program, "#!/bin/sh\n# userns_allowed\nexit 1\n", true));
        QVERIFY(put(nightly + "/nightly-receipt.json", "{\"commit\":\"0123456789\"}"));
        const auto head = [&] {
            QProcess p; p.start("git", {"-C", base + "/upstream", "rev-parse", "HEAD"});
            return p.waitForFinished() ? QString::fromLatin1(p.readAllStandardOutput().trimmed()) : QString();
        };
        const QString pinned = head();
        QCOMPARE(pinned.size(), 40);
        QVERIFY(put(base + "/upstream/later.txt", "two\n"));
        QVERIFY(git(base + "/upstream", {"add", "."}) && git(base + "/upstream", {"commit", "-qm", "later"}));
        QVERIFY(QDir().mkpath(data + "/component-trees/" + id + "/source") && QDir().mkpath(data + "/component-trees/" + id + "/build"));
        QVERIFY(put(data + "/component-trees/" + id + "/component-tree.json",
            "{\"commit\":\"0123456789" + QByteArray(30, 'a') + "\",\"repos\":{\"darlinghq/fixture\":{\"path\":\".\",\"sha\":\"" + pinned.toLatin1() + "\"}}}"));

        {
            // A missing library starts at the same commit, but nothing can verify it and the agent may add files.
            TroubleshootingDialog other(QJsonObject{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/a.dylib"}, {"launcher", launcher}});
            QTRY_VERIFY(other.property("authenticated").isValid());
            other.show();
            other.chooseActions(false, false, true, "claude");
            QTRY_VERIFY(other.findChild<QDialog *>("fixConfirmDialog"));
            other.findChild<QLineEdit *>("fixRepository")->setText("darlinghq/fixture");
            const QString said = other.findChild<QLabel *>("fixBase")->text(), sent = other.findChild<QTextEdit *>("fixData")->toPlainText();
            QVERIFY2(said.contains("only a fix for a missing symbol"), qPrintable(said));
            QVERIFY2(sent.contains("at commit " + pinned) && sent.contains("Add meaningful tests"), qPrintable(sent));
        }
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}, {"launcher", launcher}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        auto *shown = box->findChild<QTextEdit *>("fixData");
        auto *verifiable = box->findChild<QLabel *>("fixBase");
        auto *repo = box->findChild<QLineEdit *>("fixRepository");
        repo->setText("darlinghq/other");
        QVERIFY2(verifiable->text().contains("cannot be verified") && verifiable->text().contains("does not hold darlinghq/other"), qPrintable(verifiable->text()));
        QVERIFY(shown->toPlainText().contains("newest commit") && shown->toPlainText().contains("Add meaningful tests") && !shown->toPlainText().contains(pinned));
        repo->setText("darlinghq/fixture");
        const QString confirmed = shown->toPlainText();
        QVERIFY2(verifiable->text().contains(id) && !verifiable->text().contains("cannot"), qPrintable(verifiable->text()));
        QVERIFY2(confirmed.contains("at commit " + pinned) && confirmed.contains("edit no CMake files") && !confirmed.contains("Add meaningful tests"), qPrintable(confirmed));
        box->findChild<QPushButton *>("startSandboxedFix")->click();
        QTRY_VERIFY(dialog.findChild<BackgroundFix *>());
        auto *job = dialog.findChild<BackgroundFix *>();
        QSignalSpy finished(job, &BackgroundFix::finished);
        QVERIFY(finished.wait(40000));
        const QString result = dialog.findChild<QTextEdit *>("fixResult")->toPlainText();
        QVERIFY2(result.contains("darlinghq/fixture at " + pinned), qPrintable(result));
        QVERIFY2(dialog.findChild<QPushButton *>("startFixVerify")->isEnabled(), qPrintable(dialog.findChild<QLabel *>("fixVerifyStatus")->text()));
        // A PR is offered only while the last verification stands.
        auto *panel = dialog.findChild<FixVerifyPanel *>();
        auto *offer = dialog.findChild<QPushButton *>("offerDraftPr");
        QVERIFY(!offer->isEnabled());
        emit panel->judged(false);
        QVERIFY(!offer->isEnabled());
        emit panel->judged(true);
        QVERIFY(offer->isEnabled());
        offer->click();
        auto *pr = dialog.findChild<QDialog *>("draftPrDialog");
        QVERIFY(pr && pr->findChild<QLineEdit *>("draftPrTitle")->text().startsWith("fixture: repair") && !pr->findChild<QPushButton *>("submitDraftPr")->isEnabled());
        emit panel->runningChanged(true);
        QVERIFY(!offer->isEnabled());
        QVERIFY(!QFileInfo::exists(job->workspace() + "/source/later.txt"));
        QFile asked(job->workspace() + "/ASKED");
        QVERIFY(asked.open(QIODevice::ReadOnly));
        const QString sent = QString::fromUtf8(asked.readAll());
        QVERIFY2(sent.contains(BackgroundFix::instructions("darlinghq/fixture", true)) && confirmed.contains(BackgroundFix::instructions("darlinghq/fixture", true)), qPrintable(sent));
    }

    void aSecondLibraryWaitsForTheFirstAnswer() {
        QJsonObject needs{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/a.dylib"}};
        TroubleshootingDialog dialog(needs);
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        QSignalSpy dropped(&dialog, &TroubleshootingDialog::fixDropped);
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        needs.insert("missingLibrary", "/usr/lib/b.dylib");
        dialog.updateDiagnostic(needs, false, false);
        dialog.chooseActions(false, false, true, "claude");
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2(status->text().contains("b.dylib") && status->text().contains("waits"), qPrintable(status->text()));
        QCOMPARE(dialog.findChildren<QDialog *>("fixConfirmDialog").size(), 1);
        dialog.chooseActions(false, false, true, "claude");
        QVERIFY2(status->text().contains("already waiting"), qPrintable(status->text()));
        dialog.findChild<QPushButton *>("cancelSandboxedFix")->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        QVERIFY(box && box->findChild<QTextEdit *>("fixData")->toPlainText().contains("b.dylib"));
        QCOMPARE(dropped.count(), 0); // declined is not dropped
        dialog.reject();
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.first().first().toString(), QString("/usr/lib/b.dylib"));
    }

    void refusingAnExistingPrAsksAboutTheNextLibrary() {
        QVERIFY(put(base + "/bin/gh", "#!/bin/sh\n[ \"$1\" = search ] && echo '[{\"number\":1,\"title\":\"old\",\"state\":\"open\",\"url\":\"https://github.com/darlinghq/darling/pull/1\",\"repository\":{\"nameWithOwner\":\"darlinghq/darling\"},\"isPullRequest\":true}]'\nexit 0\n", true));
        QJsonObject needs{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/a.dylib"}};
        TroubleshootingDialog dialog(needs);
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        needs.insert("missingLibrary", "/usr/lib/b.dylib");
        dialog.updateDiagnostic(needs, false, false);
        dialog.chooseActions(false, false, true, "claude");
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2(status->text().contains("waits"), qPrintable(status->text()));
        dialog.findChild<QPushButton *>("startSandboxedFix")->click();
        QTRY_VERIFY(dialog.findChild<QDialog *>("existingPrDialog"));
        dialog.findChild<QPushButton *>("keepExistingPr")->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        QVERIFY(box && box->findChild<QTextEdit *>("fixData")->toPlainText().contains("b.dylib"));
        QVERIFY(!dialog.findChild<BackgroundFix *>());
    }

    void aSearchStillRunningIsNotOvertakenAndStartsNothingOnceClosed() {
        QVERIFY(put(base + "/bin/gh", "#!/bin/sh\n[ \"$1\" = search ] && { /usr/bin/sleep 3; echo '[]'; }\nexit 0\n", true));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        QSignalSpy dropped(&dialog, &TroubleshootingDialog::fixDropped);
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        dialog.findChild<QPushButton *>("startSandboxedFix")->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        dialog.reject();
        QCOMPARE(dropped.count(), 1);
        QTest::qWait(5000); // past the search's answer
        QVERIFY(!dialog.findChild<BackgroundFix *>());
        QVERIFY(!QFileInfo::exists(data + "/source-fixes"));
    }

    void aSecondSearchDoesNotSwallowTheConfirmedFix() {
        QVERIFY(put(base + "/bin/gh", "#!/bin/sh\n[ \"$1\" = search ] && { /usr/bin/sleep 3; echo '[]'; }\nexit 0\n", true));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.findChild<QCheckBox *>("backgroundAgent")->setChecked(false);
        dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true);
        dialog.findChild<QPushButton *>("startFixAgent")->click(); // the terminal way, searching
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        dialog.findChild<QPushButton *>("startSandboxedFix")->click();
        const QString said = dialog.findChild<QLabel *>("troubleshootingStatus")->text();
        QVERIFY2(said.contains("Still searching"), qPrintable(said));
        QVERIFY(dialog.findChild<QDialog *>("fixConfirmDialog")->isVisible());
        dialog.reject(); // before the search ends, so that no terminal is opened
    }

    void anUnusableLoginIsSaidBeforeAnythingIsCloned() {
        QVERIFY(put(base + "/home/.claude/.credentials.json", "{\"claudeAiOauth\": {\"refreshToken\": \"r\", \"expiresAt\": 1000}}"));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.chooseActions(false, false, true, "claude");
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2(status->text().contains("login ends"), qPrintable(status->text()));
        QVERIFY(!dialog.findChild<QDialog *>("fixConfirmDialog"));
        QVERIFY(!QFileInfo::exists(data + "/source-fixes"));
    }

    void opencodeIsRefusedWithTheReason() {
        QVERIFY(put(base + "/bin/opencode", "#!/bin/sh\n", true));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.chooseActions(false, false, true, "opencode");
        auto *status = dialog.findChild<QLabel *>("troubleshootingStatus");
        QTRY_VERIFY2(status->text().contains("database"), qPrintable(status->text()));
        QVERIFY(!dialog.findChild<QDialog *>("fixConfirmDialog"));
    }
};
QTEST_MAIN(BackgroundFixTest)
#include "backgroundfix_test.moc"
