// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverify_fixture.h"
#include "fixverifypanel.h"
#include "nightly_fixture.h"
#include "prefixstate.h"
#include "troubleshooting.h"
#include <QCheckBox>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLibraryInfo>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QResource>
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
    put("source/a.txt", json.load(open("TROUBLESHOOTING.json")).get("content", "changed\n"))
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
QByteArray gitSays(const QString &dir, const QStringList &args) {
    QProcess p;
    p.start("git", QStringList{"-C", dir} + args);
    return p.waitForFinished() && p.exitCode() == 0 ? p.readAllStandardOutput().trimmed() : QByteArray();
}
}
// Outside the namespace, as the resource macros require.
static void embeddedBuildTool(bool registered) {
    if (registered) { Q_INIT_RESOURCE(fixverify_tools); }
    else { Q_CLEANUP_RESOURCE(fixverify_tools); }
}

class BackgroundFixTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> root;
    QString base, data;
    QByteArray path = qgetenv("PATH");
    QString standIn; // the resource file that stands in for the embedded build tool while set
    const QString procRoot = PrefixState::systemProcFs().procRoot;

    // A component tree of the nightly <id> that pins darlinghq/fixture one commit behind the newest.
    bool pin(const QString &id, QString *pinned) {
        *pinned = QString::fromLatin1(gitSays(base + "/upstream", {"rev-parse", "HEAD"}));
        const QString tree = data + "/component-trees/" + id;
        return pinned->size() == 40 && put(base + "/upstream/later.txt", "two\n")
            && git(base + "/upstream", {"add", "."}) && git(base + "/upstream", {"commit", "-qm", "later"})
            && QDir().mkpath(tree + "/source") && QDir().mkpath(tree + "/build") && writeTree(id, pinned->toLatin1());
    }
    bool writeTree(const QString &id, const QByteArray &sha) {
        return put(data + "/component-trees/" + id + "/component-tree.json", "{\"commit\":\"0123456789" + QByteArray(30, 'a')
                   + "\",\"repos\":{\"darlinghq/fixture\":{\"path\":\".\",\"sha\":\"" + sha + "\"}}}");
    }
    // BackgroundFix names no build tool, so the embedded one is replaced: of two resources at one path the one
    // registered first wins. The tool deletes its own folder, so the fake records below the test's folder.
    bool replaceBuildTool(const QString &folder) {
        const QByteArray tool = "__file__ = '" + (folder + "/build.py").toUtf8() + "'\n" + kBuildTool;
        if (!put(folder + "/tool.py", tool) || !put(folder + "/tool.qrc",
                "<RCC><qresource prefix='/launcher/verify'><file alias='darling-verify-build.py'>tool.py</file></qresource></RCC>\n"))
            return false;
        if (QProcess::execute(QLibraryInfo::path(QLibraryInfo::LibraryExecutablesPath) + "/rcc",
                              {"--binary", "-o", folder + "/tool.rcc", folder + "/tool.qrc"}) != 0) return false;
        embeddedBuildTool(false);
        if (!QResource::registerResource(folder + "/tool.rcc")) return false;
        standIn = folder + "/tool.rcc";
        embeddedBuildTool(true); // as the launcher does before it unpacks the tool
        QFile unpacked(":/launcher/verify/darling-verify-build.py");
        return unpacked.open(QIODevice::ReadOnly) && unpacked.readAll() == tool;
    }
private slots:
    void anAppStoreAppAddsTheReceiptRule() {
        for (const bool fromStore : {false, true})
            QCOMPARE(BackgroundFix::instructions("darlinghq/fixture", false, fromStore).contains(kStoreAppRule), fromStore);
    }
    void init() {
        // Not under /tmp: the sandbox mounts its own there.
        root = std::make_unique<QTemporaryDir>(QCoreApplication::applicationDirPath() + "/backgroundfix-XXXXXX");
        QVERIFY(root->isValid());
        base = QFileInfo(root->path()).canonicalFilePath();
        data = base + "/home/.darling-launcher";
        qputenv("HOME", (base + "/home").toUtf8());
        qputenv("XDG_CONFIG_HOME", (base + "/home/.config").toUtf8());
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
    void cleanup() {
        QThreadPool::globalInstance()->waitForDone(); qputenv("PATH", path); // a queued search must not find the real gh
        PrefixState::systemProcFs().procRoot = procRoot;
        if (!standIn.isEmpty()) QResource::unregisterResource(standIn);
        standIn.clear();
        embeddedBuildTool(true);
    }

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
        QString pinned;
        QVERIFY(pin(id, &pinned));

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

    // From the report the window makes to the offered PR; the expected values follow tools/darling-verify-build.py
    // and Window::diagnostic, not BackgroundFix.
    void theVerificationGetsWhatTheReportSays_data() {
        QTest::addColumn<QString>("content"); QTest::addColumn<bool>("helps"); QTest::addColumn<bool>("blocked");
        QTest::newRow("patch-helps") << "_a _b\n" << true << false;
        QTest::newRow("patch-does-not-help") << "_a\n" << false << false;
        QTest::newRow("a-blocked-app-took-its-place") << "_a _b\n" << true << true;
    }
    void theVerificationGetsWhatTheReportSays() {
        QFETCH(QString, content); QFETCH(bool, helps); QFETCH(bool, blocked);
        const QString prefix = base + "/prefix", t = prefix + ".t", app = "/Applications/X.app/Contents/MacOS/X";
        const QString launcher = makeNightly(fakeDarling("[ \"$1\" != exec ] || echo \"$DPREFIX $2\" >> \"$DPREFIX.t/apps\"\n" + kGuest));
        for (const QString &dir : {prefix + "/private/etc", t + "/proc"}) QVERIFY(QDir().mkpath(dir));
        QString error, pinned;
        QVERIFY2(NightlyRuntime::recordRuntime(launcher, prefix, &error), qPrintable(error));
        PrefixState::systemProcFs().procRoot = t + "/proc";
        QVERIFY(pin(kNightlyId, &pinned));
        QVERIFY(replaceBuildTool(t + "/tool"));
        // The tree the patch has to give, made without the launcher.
        QVERIFY(git(base, {"clone", "-q", base + "/upstream", base + "/expected"}) && git(base + "/expected", {"checkout", "-q", pinned}));
        QVERIFY(put(base + "/expected/a.txt", content.toUtf8()) && git(base + "/expected", {"add", "a.txt"}));
        const QString patched = QString::fromLatin1(gitSays(base + "/expected", {"write-tree"}));
        QCOMPARE(patched.size(), 40);

        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture Name"}, {"bundle", "Applications/X.app"}, {"executable", "X"},
            {"sourceBundle", "System/Applications/Source.app"}, {"prefix", prefix}, {"sourceVolume", base + "/volume"}, {"sourceMounted", true},
            {"sourceAvailable", true}, {"launcher", launcher}, {"runtime", base + "/runtime-root"},
            {"loaderOutput", "dyld: Symbol not found: _b\n  Referenced from: " + app + "\n  Expected in: /usr/lib/libx.dylib\n"},
            {"exit", "134"}, {"dependencyChain", QJsonArray{}}, {"missingLibrary", "/usr/lib/libx.dylib"}, {"missingSymbol", "_b"},
            {"content", content}}); // only for the fake agent
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        box->findChild<QLineEdit *>("fixRepository")->setText("darlinghq/fixture");
        box->findChild<QPushButton *>("startSandboxedFix")->click();
        QTRY_VERIFY(dialog.findChild<BackgroundFix *>());
        auto *job = dialog.findChild<BackgroundFix *>();
        QSignalSpy finished(job, &BackgroundFix::finished);
        QVERIFY(finished.wait(40000));
        auto *panel = dialog.findChild<FixVerifyPanel *>();
        QVERIFY(panel);
        auto *offer = dialog.findChild<QPushButton *>("offerDraftPr");
        auto *verify = panel->findChild<QPushButton *>("startFixVerify");
        auto *status = panel->findChild<QLabel *>("fixVerifyStatus");
        QVERIFY2(verify->isEnabled(), qPrintable(status->text()));
        QVERIFY(!offer->isEnabled());
        if (blocked) {
            const QJsonObject record{{"bundle", "Applications/X.app"}, {"blocked", "Not supported here."}};
            QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{record}}}, &error));
            verify->click();
            QVERIFY2(status->text().contains("Not supported here."), qPrintable(status->text()));
            QVERIFY(!panel->isRunning());
            QVERIFY(!QFileInfo::exists(t + "/apps"));
            return;
        }
        verify->click();
        QTRY_VERIFY2_WITH_TIMEOUT(panel->findChild<QMessageBox *>("fixVerifyConsent"), qPrintable(status->text()), 30000);
        // The result stays open while its verification runs.
        auto *result = dialog.findChild<QDialog *>("fixResultDialog");
        result->reject();
        result->close();
        QVERIFY(result->isVisible() && panel->isRunning());
        panel->findChild<QMessageBox *>("fixVerifyConsent")->findChild<QPushButton *>("acceptFixVerify")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!panel->isRunning(), 40000);
        QVERIFY2(status->text().startsWith(helps ? "Verified: " : "Not verified: "), qPrintable(status->text()));
        if (!helps) QVERIFY2(status->text().contains("still does not work"), qPrintable(status->text()));
        QCOMPARE(offer->isEnabled(), helps);

        QFile recorded(t + "/tool/build.args");
        QVERIFY(recorded.open(QIODevice::ReadOnly));
        const QJsonObject got = QJsonDocument::fromJson(recorded.readAll()).object();
        const QString out = got.value("--out").toString();
        QVERIFY2(QRegularExpression("\\A" + QRegularExpression::escape(data + "/verify/") + "[0-9a-f]{12}/out\\z").match(out).hasMatch(), qPrintable(out));
        const QString tree = data + "/component-trees/" + kNightlyId;
        const QJsonObject wanted{{"--nightly", data + "/runtimes/" + kNightlyId}, {"--source", tree + "/source"}, {"--build", tree + "/build"},
            {"--clone", data + "/clean/fixture"}, {"--repository", "darlinghq/fixture"}, {"--base", pinned},
            {"--patch", data + "/fixes/" + QFileInfo(job->workspace()).fileName() + ".patch"}, {"--tree", patched},
            {"--image", "/usr/lib/libx.dylib"}, {"--out", out}};
        QCOMPARE(QJsonDocument(got).toJson(), QJsonDocument(wanted).toJson());
        // Once as it is, then three times each without and with the patch.
        QFile started(t + "/apps");
        QVERIFY(started.open(QIODevice::ReadOnly));
        QCOMPARE(started.readAll(), (prefix + ' ' + app + '\n').toUtf8().repeated(7));
        QVERIFY(result->isVisible());
        result->reject();
        QVERIFY(!result->isVisible());
    }

    void aTreeThatChangedDuringTheAgentRunCannotBeVerified() {
        const QString launcher = makeNightly(fakeDarling("exit 1"));
        QString pinned;
        QVERIFY(pin(kNightlyId, &pinned));
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingSymbol", "_FixtureSymbol"}, {"launcher", launcher}});
        QTRY_VERIFY(dialog.property("authenticated").isValid()); // its answer also writes the status line
        dialog.show();
        dialog.chooseActions(false, false, true, "claude");
        QTRY_VERIFY(dialog.findChild<QDialog *>("fixConfirmDialog"));
        auto *box = dialog.findChild<QDialog *>("fixConfirmDialog");
        box->findChild<QLineEdit *>("fixRepository")->setText("darlinghq/fixture");
        box->findChild<QPushButton *>("startSandboxedFix")->click();
        // The run starts from the commit that was confirmed; the tree now names the newer one.
        const QByteArray newer = gitSays(base + "/upstream", {"rev-parse", "HEAD"});
        QVERIFY(newer.size() == 40 && newer != pinned.toLatin1() && writeTree(kNightlyId, newer));
        QTRY_VERIFY(dialog.findChild<BackgroundFix *>());
        QSignalSpy finished(dialog.findChild<BackgroundFix *>(), &BackgroundFix::finished);
        QVERIFY(finished.wait(40000));
        QVERIFY2(dialog.findChild<QTextEdit *>("fixResult")->toPlainText().contains("darlinghq/fixture at " + pinned), "another start");
        const QString status = dialog.findChild<QLabel *>("fixVerifyStatus")->text();
        QVERIFY2(status.contains("did not start from the commit " + QString(kNightlyId)), qPrintable(status));
        QVERIFY(!dialog.findChild<QPushButton *>("startFixVerify")->isEnabled());
        QVERIFY(!dialog.findChild<QPushButton *>("offerDraftPr")->isEnabled());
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
        // The terminal way is offered only where this exists.
        QVERIFY(put(base + "/bin/xdg-terminal-exec", "#!/bin/sh\n", true));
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
