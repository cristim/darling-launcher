// SPDX-License-Identifier: GPL-3.0-or-later
#include "launchenv.h"
#include "troubleshooting.h"
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextEdit>
#include <QTextBrowser>
#include <QTextDocument>
#include <QThreadPool>
#include <QTimer>
#include <QPointer>
#include <QSettings>
#include <QtTest>
// A search that is still queued would otherwise start the real gh.
static void restorePath(const QByteArray &path) { QThreadPool::globalInstance()->waitForDone(); qputenv("PATH", path); }
class TroubleshootingTest : public QObject {
    Q_OBJECT
    QTemporaryDir isolatedHome;
private slots:
    void initTestCase() {
        QVERIFY(isolatedHome.isValid());
        QFile gh(isolatedHome.path() + "/gh"); QVERIFY(gh.open(QIODevice::WriteOnly)); gh.write("#!/bin/sh\nexit 1\n"); gh.close(); // tests without their own stand-in must not reach the real one
        QVERIFY(gh.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)); qputenv("PATH", isolatedHome.path().toUtf8() + ':' + qgetenv("PATH"));
        qputenv("HOME", isolatedHome.path().toUtf8()); qputenv("DARLING_LAUNCHER_LOCK_DIR", (isolatedHome.path() + "/locks").toUtf8());
    }
    void rememberedLaunchChoicesAndMountOffer() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("XDG_CONFIG_HOME", temporary.path().toUtf8());
        LauncherTroubleshooting::saveRecoveryChoices({true, true, false, true, "codex"});
        LaunchChoicesDialog choices("Fixture", false); choices.show();
        QVERIFY(!choices.findChild<QCheckBox *>("launchImportOption")->isVisible());
        QSignalSpy mount(&choices, &LaunchChoicesDialog::mountRequested); choices.findChild<QPushButton *>("launchMountSource")->click(); QCOMPARE(mount.count(), 1);
        QVERIFY(choices.findChild<QCheckBox *>("rememberLaunchChoices")->isChecked()); QVERIFY(choices.choices().report);
        choices.show(); choices.setSourceAvailability(false, false);
        QVERIFY(choices.findChild<QCheckBox *>("launchImportOption")->isVisible()); QVERIFY(!choices.findChild<QCheckBox *>("launchImportOption")->isEnabled()); QVERIFY(!choices.findChild<QPushButton *>("launchMountSource")->isVisible());
        choices.setSourceAvailability(true, true); QVERIFY(choices.findChild<QCheckBox *>("launchImportOption")->isVisible()); QVERIFY(!choices.findChild<QPushButton *>("launchMountSource")->isVisible());
        choices.findChild<QCheckBox *>("rememberLaunchChoices")->setChecked(false); LauncherTroubleshooting::saveRecoveryChoices(choices.choices()); QVERIFY(!LauncherTroubleshooting::recoveryChoices().remember);
    }

    void pipelineConsentStatesIsolationHonestly() {
        QTemporaryDir bin; QVERIFY(bin.isValid()); const auto oldPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { restorePath(oldPath); });
        for (const char *name : {"claude", "opencode"}) { QFile f(bin.path() + '/' + name); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("#!/bin/sh\n"); f.close(); QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::ExeOwner)); }
        qputenv("PATH", bin.path().toUtf8());
        PipelineConsentDialog dialog("/home/u/.darling/trace.jsonl", {{"missingSymbol", "_CFFoo"}, {"missingLibrary", "CoreFoundation"}}); dialog.show();
        QVERIFY(!dialog.options().fromStore);
        QVERIFY(PipelineConsentDialog("t", {{"origin", "app-store"}}).options().fromStore);
        const QString text = dialog.findChild<QLabel *>("pipelineIsolation")->text();
        for (const char *must : {"goes to the research agent's service", "keeps the trace copy, every agent's output log and an audit log", "closed (mode 000)", "not a consistent rewrite", "short list of environment variables", "OpenCode is asked to deny", "network access off", "Not approved for Apple stock apps until a per-stage sandbox exists.", "runs as your user account", "Codex can read anywhere", "not enforced against", "per-stage sandbox (namespaces", "session history", "/home/u/.darling/trace.jsonl", "never the trace or the research facts"})
            QVERIFY2(text.contains(must), must);
        auto *ok = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok);
        QVERIFY(!ok->isEnabled()); dialog.findChild<QCheckBox *>("approvePipeline")->setChecked(true); QVERIFY(ok->isEnabled());
        const auto options = dialog.options();
        QCOMPARE(options.agents, QStringList({"claude", "opencode", "claude", "opencode", "claude"})); // providers alternate when several are installed
        QCOMPARE(options.symbol, QString("_CFFoo")); QCOMPARE(options.trace, QString("/home/u/.darling/trace.jsonl"));
    }
    void mountOfferTracksAvailability() {
        QJsonObject data{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/fixture.dylib"}};
        TroubleshootingDialog popup(data); popup.show();
        auto *copy = popup.findChild<QCheckBox *>("importDependencyOption");
        auto *mount = popup.findChild<QPushButton *>("mountDependencySource");
        QVERIFY(!copy->isVisible()); QVERIFY(mount->isVisible());
        QSignalSpy requested(&popup, &TroubleshootingDialog::mountRequested); mount->click(); QCOMPARE(requested.count(), 1);
        data.insert("sourceMounted", true); popup.updateDiagnostic(data, true, false);
        QVERIFY(copy->isVisible()); QVERIFY(copy->isEnabled()); QVERIFY(!mount->isVisible());
        copy->setChecked(true); data.insert("sourceMounted", false); popup.updateDiagnostic(data, false, false);
        QVERIFY(!copy->isVisible()); QVERIFY(!copy->isChecked()); QVERIFY(mount->isVisible());
        data.insert("sourceAvailable", false); popup.updateDiagnostic(data, false, false);
        QVERIFY(copy->isVisible()); QVERIFY(!copy->isEnabled()); QVERIFY(!mount->isVisible()); QVERIFY(copy->toolTip().contains("No APFS/HFS"));
    }

    void missingDependencyChoices() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const auto oldPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { restorePath(oldPath); });
        auto write = [&](const QString &name, const QByteArray &contents) { QFile file(temporary.path() + '/' + name); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        QVERIFY(write("codex", "#!/bin/sh\nprintf '%s\\n' \"$*\" > '" + temporary.path().toUtf8() + "/agent-calls'\nprintf 'working\\n'\n/usr/bin/sleep 1\nprintf 'finished\\n'\n"));
        QVERIFY(write("gh", "#!/bin/sh\nprintf '%s\\n' \"$*\" >> '" + temporary.path().toUtf8() + "/gh-calls'\nif [ \"$1\" = search ]; then echo '[]'; fi\nif [ \"$1\" = issue ]; then while [ \"$#\" -gt 0 ]; do if [ \"$1\" = --body-file ]; then /usr/bin/cat \"$2\" > '" + temporary.path().toUtf8() + "/approved-body'; fi; shift; done; echo https://example.invalid/issues/1; fi\n"));
        qputenv("PATH", temporary.path().toUtf8());
        QVERIFY(LauncherTroubleshooting::backgroundArguments("codex", "test").contains("workspace-write")); QCOMPARE(LauncherTroubleshooting::backgroundArguments("claude", "test").first(), "--print"); QCOMPARE(LauncherTroubleshooting::backgroundArguments("opencode", "test").first(), "run"); QVERIFY(LauncherTroubleshooting::backgroundArguments("unknown", "test").isEmpty());
        { const auto args = LauncherTroubleshooting::backgroundArguments("claude", "the prompt", {{"/clone", "/prefix"}, {"Bash(git -C /clone:*)", "Bash(/tools/run.sh:*)"}});
          QCOMPARE(args.last(), "the prompt"); QCOMPARE(args.at(args.size() - 2), "--"); QVERIFY(args.indexOf("--add-dir") >= 0); QVERIFY(args.contains("/clone")); QVERIFY(args.contains("/prefix"));
          const QString tools = args.at(args.indexOf("--allowedTools") + 1); QVERIFY(tools.contains("Bash(git -C /clone:*)")); QVERIFY(tools.contains("Bash(/tools/run.sh:*)")); QVERIFY(!tools.contains("Bash(env")); QVERIFY(!tools.contains("Bash(cp")); QVERIFY(!tools.contains("Bash(git:*)")); }
        QWidget owner; owner.show();
        const QString prefix = temporary.path() + "/prefix", source = temporary.path() + "/source"; QVERIFY(QDir().mkpath(prefix)); QVERIFY(QDir().mkpath(source));
        QJsonObject data{{"app", "Fixture"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}, {"sourceBundle", "Applications/Fixture.app"}, {"prefix", prefix}, {"sourceVolume", source}, {"launcher", "/fake/darling"}, {"missingLibrary", "/usr/lib/fixture.dylib"}, {"missingSymbol", "_Fixture"}, {"sourceMounted", true}, {"loaderOutput", "Symbol not found: _Fixture"}};
        auto *popup = new TroubleshootingDialog(data, &owner); popup->setAttribute(Qt::WA_DeleteOnClose); popup->show(); popup->updateDiagnostic(data, true, false);
        auto *copy = popup->findChild<QCheckBox *>("importDependencyOption"), *report = popup->findChild<QCheckBox *>("reportIssueOption"), *ai = popup->findChild<QCheckBox *>("aiFixOption"), *consent = popup->findChild<QCheckBox *>("approveAgentData");
        QVERIFY(copy && report && ai); QVERIFY(!copy->isChecked() && !report->isChecked() && !ai->isChecked());
        QVERIFY(!popup->findChild<QTextEdit *>("troubleshootingData")->isVisible()); popup->findChild<QPushButton *>("showDependencyDetails")->click(); QVERIFY(popup->findChild<QTextEdit *>("troubleshootingData")->isVisible());
        auto *apply = popup->findChild<QPushButton *>("runDependencyActions"); QVERIFY(!apply->isEnabled()); QVERIFY(!ai->isEnabled()); copy->setChecked(true); report->setChecked(true); QVERIFY(apply->isEnabled()); consent->setChecked(true);
        data.insert("loaderOutput", "Symbol not found: _Fixture\nExpected in: /usr/lib/fixture.dylib"); popup->updateDiagnostic(data, true, false); QVERIFY(!consent->isChecked());
        popup->findChild<QLineEdit *>("agentWorkspace")->setText(temporary.path() + "/work"); QTRY_VERIFY(popup->property("authenticated").toBool());
        QSignalSpy imports(popup, &TroubleshootingDialog::importRequested); apply->click(); QCOMPARE(imports.count(), 1);
        QFile calls(temporary.path() + "/gh-calls"); QVERIFY(calls.open(QIODevice::ReadOnly)); QVERIFY(!calls.readAll().contains("issue create")); calls.close();
        auto *issue = popup->findChild<QDialog *>("issueApprovalDialog"); QVERIFY(issue); QVERIFY(issue->findChild<QTextEdit *>("issueBody")->toPlainText().contains("DPREFIX=")); issue->reject(); QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        popup->reviewIssue(); issue = popup->findChild<QDialog *>("issueApprovalDialog"); QVERIFY(issue);
        QCOMPARE(issue->findChild<QLineEdit *>("issueRepository")->text(), QString("darlinghq/darling")); QVERIFY(issue->findChild<QLineEdit *>("issueRepository")->isReadOnly());
        issue->findChild<QLineEdit *>("issueTitle")->clear(); issue->findChild<QPushButton *>("approveCompletedIssue")->click(); QVERIFY(issue->findChild<QLabel *>("issueSubmissionStatus")->text().contains("Complete the title")); issue->findChild<QLineEdit *>("issueTitle")->setText("Fixture missing dependency"); const QString approved = "Exact reviewed draft\nLiteral $(echo secret) and `literal` remain text.\n"; issue->findChild<QTextEdit *>("issueBody")->setPlainText("see /home/someone/log"); issue->findChild<QPushButton *>("approveCompletedIssue")->click(); QVERIFY(issue->findChild<QLabel *>("issueSubmissionStatus")->text().contains("Not sent: the issue contains a home folder path"));
        QTRY_VERIFY(issue->findChild<QTextBrowser *>("existingPrs"));
        QVERIFY2(issue->findChild<QTextBrowser *>("existingPrs")->toPlainText().contains("No existing issue or PR found for _Fixture, fixture.dylib"), qPrintable(issue->findChild<QTextBrowser *>("existingPrs")->toPlainText()));
        issue->findChild<QTextEdit *>("issueBody")->setPlainText(approved); issue->findChild<QPushButton *>("approveCompletedIssue")->click();
        QTRY_VERIFY(issue->findChild<QLabel *>("issueSubmissionStatus")->text().startsWith("Issue submitted:"));
        QVERIFY(calls.open(QIODevice::ReadOnly)); QVERIFY(calls.readAll().contains("issue create --repo darlinghq/darling")); calls.close();
        QFile body(temporary.path() + "/approved-body"); QVERIFY(body.open(QIODevice::ReadOnly)); QCOMPARE(QString::fromUtf8(body.readAll()), approved);
        QPointer<TroubleshootingDialog> remaining(popup); popup->reject(); QTRY_VERIFY(remaining.isNull());
        QVERIFY(QFile::remove(temporary.path() + "/codex")); TroubleshootingDialog noTools(data); QVERIFY(!noTools.findChild<QCheckBox *>("aiFixOption")->isEnabled()); QVERIFY(!noTools.findChild<QCheckBox *>("importDependencyOption")->isEnabled());
    }

    void issueDraftTracksChainAndPreservesEdits() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { restorePath(path); });
        QFile gh(temporary.path() + "/gh"); QVERIFY(gh.open(QIODevice::WriteOnly)); gh.write("#!/bin/sh\nexit 0\n"); gh.close(); QVERIFY(gh.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)); qputenv("PATH", temporary.path().toUtf8());
        QJsonObject data{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/a.dylib"}};
        TroubleshootingDialog popup(data); popup.reviewIssue(); auto *draft = popup.findChild<QDialog *>("issueApprovalDialog"); QVERIFY(draft);
        auto *body = draft->findChild<QTextEdit *>("issueBody"); auto *approve = draft->findChild<QPushButton *>("approveCompletedIssue"); QTRY_VERIFY(approve->isEnabled());
        data.insert("dependencyChain", QJsonArray{QJsonObject{{"library", "/usr/lib/a.dylib"}}}); popup.updateDiagnostic(data, false, false); QVERIFY(body->toPlainText().contains("/usr/lib/a.dylib"));
        body->setPlainText("My redacted draft"); body->document()->setModified(true);
        data.insert("dependencyChain", QJsonArray{QJsonObject{{"library", "/usr/lib/a.dylib"}}, QJsonObject{{"library", "/usr/lib/b.dylib"}}}); popup.updateDiagnostic(data, false, false);
        QCOMPARE(body->toPlainText(), QString("My redacted draft")); QVERIFY(!approve->isEnabled()); auto *refresh = draft->findChild<QPushButton *>("refreshIssueDraft"); QVERIFY(refresh->isVisible());
        refresh->click(); QVERIFY(body->toPlainText().contains("/usr/lib/b.dylib")); QVERIFY(approve->isEnabled());
    }

    void noBackgroundAgentIsStarted_data() {
        QTest::addColumn<QString>("agent"); QTest::addColumn<bool>("missing");
        for (const char *agent : {"claude", "codex", "opencode"}) for (bool missing : {false, true})
            QTest::addRow("%s-%s", agent, missing ? "missing-library" : "crash") << agent << missing;
    }
    void noBackgroundAgentIsStarted() {
        QFETCH(QString, agent); QFETCH(bool, missing);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const auto home = qgetenv("HOME"), path = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("HOME", home); restorePath(path); });
        qputenv("HOME", temporary.path().toUtf8()); qputenv("PATH", temporary.path().toUtf8());
        for (const QString &name : {"claude", "codex", "opencode", "xdg-terminal-exec", "gh"}) {
            QFile file(temporary.path() + '/' + name); QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(name == "gh" ? QByteArray("#!/bin/sh\nexit 1\n") : "#!/bin/sh\nprintf x > '" + temporary.path().toUtf8() + "/agent-ran'\n"); file.close();
            QVERIFY(file.setPermissions(QFile::ReadOwner | QFile::ExeOwner));
        }
        QVERIFY(QDir().mkpath(temporary.path() + "/prefix"));
        QJsonObject data{{"app", "Fixture"}, {"prefix", temporary.path() + "/prefix"}};
        if (missing) data.insert("missingLibrary", "/usr/lib/fixture.dylib");
        TroubleshootingDialog dialog(data); dialog.show(); dialog.chooseActions(false, false, true, agent);
        QTest::qWait(500);
        QVERIFY2(!QFileInfo::exists(temporary.path() + "/agent-ran"), "a background agent was started");
        QVERIFY(!dialog.findChild<QCheckBox *>("backgroundAgent")->isEnabled());
        QVERIFY(dialog.findChild<QCheckBox *>("backgroundAgent")->toolTip().contains("bubblewrap"));
        QVERIFY(!dialog.findChild<QDialog *>("fixConfirmDialog"));
        if (missing) QVERIFY(!dialog.findChild<QCheckBox *>("aiFixOption")->isEnabled());
        LaunchChoicesDialog choices("Fixture", false); QVERIFY(!choices.findChild<QCheckBox *>("launchAiOption")->isEnabled()); QVERIFY(!choices.choices().ai);
        QVERIFY(dialog.findChild<QPushButton *>("startFixAgent")->isVisibleTo(&dialog)); // the terminal way stays
    }
    void agentScriptsRefuseHostileInput() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("HOME", temporary.path().toUtf8());
        const QString prefix = temporary.path() + "/prefix", workspace = temporary.path() + "/ws", clone = temporary.path() + "/clone";
        QVERIFY(QDir().mkpath(prefix + "/Applications/Fixture.app/Contents/MacOS")); QVERIFY(QDir().mkpath(prefix + "/.darling-launcher")); QVERIFY(QDir().mkpath(workspace)); QVERIFY(QDir().mkpath(clone));
        auto touch = [](const QString &path) { QDir().mkpath(QFileInfo(path).absolutePath()); QFile f(path); return f.open(QIODevice::WriteOnly) && f.write("x") == 1; };
        QVERIFY(touch(workspace + "/payload")); QVERIFY(touch(temporary.path() + "/outside")); QVERIFY(touch(prefix + "/Applications/Fixture.app/Contents/MacOS/Fixture"));
        QVERIFY(QFile::link(temporary.path() + "/outside", workspace + "/link"));
        const QJsonObject diagnostic{{"prefix", prefix}, {"runtime", temporary.path()}, {"launcher", temporary.path() + "/darling"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}};
        const auto tools = LauncherTroubleshooting::prepareAgentTools(diagnostic, workspace, clone); QVERIFY2(tools.valid(), qPrintable(tools.error));
        auto status = [](const QString &script, const QStringList &args) { QProcess p; p.start(script, args); p.waitForFinished(10000); return p.exitCode(); };
        QCOMPARE(status(tools.deploy, {workspace + "/payload", "lib/ok.dylib"}), 0); QVERIFY(QFileInfo::exists(prefix + "/lib/ok.dylib"));
        for (const QString &bad : {"../escape", "/abs", "./.darling-launcher/key", ".darling-launcher/backups/x", "Applications/Fixture.app/Contents/MacOS/Fixture", "./Applications/Fixture.app/Contents/MacOS/Fixture"})
            { QVERIFY2(status(tools.deploy, {workspace + "/payload", bad}) != 0, qPrintable(bad)); }
        QVERIFY(!QFileInfo::exists(prefix + "/.darling-launcher/key")); QCOMPARE(QFileInfo(prefix + "/Applications/Fixture.app/Contents/MacOS/Fixture").size(), qint64(1));
        QVERIFY(status(tools.deploy, {workspace + "/link", "lib/link.dylib"}) != 0); QVERIFY(status(tools.deploy, {temporary.path() + "/outside", "lib/outside.dylib"}) != 0);
        QVERIFY(QFile::link(temporary.path(), prefix + "/hop")); QVERIFY(status(tools.deploy, {workspace + "/payload", "hop/escaped"}) != 0); QVERIFY(!QFileInfo::exists(temporary.path() + "/escaped"));
        for (const QString &bad : {"-c", "config", "push", "clone", "fetch", "worktree", "checkout"}) QVERIFY2(status(tools.git, {bad}) != 0, qPrintable(bad));
        QVERIFY(status(tools.git, {"commit", "-c", "core.hooksPath=/tmp"}) != 0); QVERIFY(status(tools.git, {"diff", "--no-index", "/dev/null", "/etc/passwd"}) != 0); QVERIFY(status(tools.git, {"log", "--output=/tmp/x"}) != 0);
    }
    // The script's filter and keepForApps() come from one list: the same variables must arrive both ways.
    void agentRunScriptPassesWhatTheLauncherWould() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("HOME", temporary.path().toUtf8());
        const QString prefix = temporary.path() + "/prefix", workspace = temporary.path() + "/ws", clone = temporary.path() + "/clone";
        const QString darling = temporary.path() + "/darling", seen = temporary.path() + "/seen";
        QVERIFY(QDir().mkpath(prefix)); QVERIFY(QDir().mkpath(workspace)); QVERIFY(QDir().mkpath(clone));
        {
            QFile fake(darling); QVERIFY(fake.open(QIODevice::WriteOnly));
            fake.write("#!/bin/sh\ncat /proc/$$/environ > '" + seen.toUtf8() + "'\n"); // as received, before the shell adds any
            QVERIFY(fake.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        const QJsonObject diagnostic{{"prefix", prefix}, {"runtime", temporary.path()}, {"launcher", darling}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}};
        const auto tools = LauncherTroubleshooting::prepareAgentTools(diagnostic, workspace, clone); QVERIFY2(tools.valid(), qPrintable(tools.error));
        QProcessEnvironment given;
        const QList<QPair<QString, QString>> variables{{"PATH", "/usr/bin:/bin"}, {"HOME", temporary.path()}, {"LANG", "C"}, {"LC_ALL", "C"},
            {"DARLING_NOOVERLAYFS", "1"}, {"DARLING_NONROOT", "1"}, {"PULSE_COOKIE", "/c"}, {"KRB5_CONFIG", "/k"}, {"DYLD_PRINT_LIBRARIES", "1"},
            {"MESA_DEBUG", "two\nGH_TOKEN=lines *  $HOME"}, {"SOMETHING_ELSE", "one\nLC_INJECTED=two"}, {"GH_TOKEN", "t"}, {"ANTHROPIC_API_KEY", "k"},
            {"DARLING_SECRET", "s"}, {"DARLING_pass", "p"}, {"__NV_X", "n"}, {"XKB_X", "x"}, {"odd.name", "x"}, {"http_proxy", "http://user:pw@proxy:1"}, {"no_proxy", "a=b,c"}, {"ALL_PROXY", ""}};
        for (const auto &[name, value] : variables) given.insert(name, value);
        // What the agent's shell could use to change the filter: both are ignored.
        given.insert("BASH_FUNC_compgen%%", "() { echo GH_TOKEN; }");
        const QString startup = temporary.path() + "/bash_env";
        { QFile f(startup); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("export DARLING_FROM_BASH_ENV=1\n"); }
        given.insert("BASH_ENV", startup);
        QProcess script; script.setProcessEnvironment(given); script.start(tools.run, QStringList());
        QVERIFY(script.waitForFinished(10000)); QVERIFY2(script.exitCode() == 0, script.readAllStandardError().constData());
        QProcessEnvironment expected = given;
        LaunchEnv::keepForApps(&expected);
        expected.insert("DPREFIX", prefix); expected.insert("DARLING_INSTALL_PREFIX", temporary.path());
        QFile file(seen); QVERIFY(file.open(QIODevice::ReadOnly));
        QStringList arrived;
        for (const QByteArray &entry : file.readAll().split('\0')) if (!entry.isEmpty()) arrived << QString::fromLocal8Bit(entry);
        QStringList wanted = expected.toStringList();
        arrived.sort(); wanted.sort();
        QCOMPARE(arrived, wanted);
        QVERIFY(!expected.contains("ANTHROPIC_API_KEY") && !expected.contains("http_proxy") && expected.contains("MESA_DEBUG"));
    }
    void agentBuildUsesTheLaunchersPrivateLock() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("HOME", temporary.path().toUtf8());
        const QByteArray previous = qgetenv("DARLING_LAUNCHER_LOCK_DIR"); auto restore = qScopeGuard([=] { qputenv("DARLING_LAUNCHER_LOCK_DIR", previous); });
        const QString workspace = temporary.path() + "/ws", clone = temporary.path() + "/clone"; QVERIFY(QDir().mkpath(workspace)); QVERIFY(QDir().mkpath(clone));
        const QJsonObject diagnostic{{"prefix", temporary.path() + "/prefix"}, {"runtime", temporary.path()}, {"launcher", temporary.path() + "/darling"}, {"bundle", "Applications/Fixture.app"}, {"executable", "Fixture"}};
        qputenv("DARLING_LAUNCHER_LOCK_DIR", (temporary.path() + "/locks").toUtf8());
        const auto tools = LauncherTroubleshooting::prepareAgentTools(diagnostic, workspace, clone); QVERIFY2(tools.valid(), qPrintable(tools.error));
        QFile build(tools.build); QVERIFY(build.open(QIODevice::ReadOnly)); const QString script = QString::fromUtf8(build.readAll());
        QVERIFY(script.contains("flock -w 1800 '" + temporary.path() + "/locks/darling-heavy-build.lock'")); QVERIFY(!script.contains("/tmp/agent-locks"));
        // The lock path is interpolated into a shell script, so it gets the same character allowlist as every other path.
        QVERIFY(QDir().mkpath(temporary.path() + "/it's"));
        qputenv("DARLING_LAUNCHER_LOCK_DIR", (temporary.path() + "/it's/locks").toUtf8());
        QVERIFY(!LauncherTroubleshooting::prepareAgentTools(diagnostic, workspace, clone).valid());
    }
    void existingPrsAreShownBeforeAnAgentStarts_data() {
        QTest::addColumn<QByteArray>("answer"); QTest::addColumn<QString>("shown"); QTest::addColumn<bool>("proceed");
        const QByteArray one = "echo '[{\"number\":7,\"title\":\"already fixes it\",\"state\":\"closed\",\"url\":\"https://github.com/darlinghq/fixture/pull/7\",\"repository\":{\"nameWithOwner\":\"darlinghq/fixture\"}}]'";
        QTest::newRow("found-then-continue") << one << "already fixes it" << true;
        QTest::newRow("found-then-stop") << one << "darlinghq/fixture #7 (closed)" << false;
        QTest::newRow("search-failed") << QByteArray("exit 1") << "This does not mean there are none" << false;
    }
    void existingPrsAreShownBeforeAnAgentStarts() {
        QFETCH(QByteArray, answer); QFETCH(QString, shown); QFETCH(bool, proceed);
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); qputenv("HOME", temporary.path().toUtf8());
        const auto previousPath = qgetenv("PATH"); const auto restore = qScopeGuard([=] { restorePath(previousPath); });
        auto write = [&](const QString &name, const QByteArray &contents) { QFile file(temporary.path() + '/' + name); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        QVERIFY(write("gh", "#!/bin/sh\n[ \"$1\" = auth ] && exit 0\nprintf '%s\\n' \"$*\" >> '" + temporary.path().toUtf8() + "/gh-calls'\n" + answer + "\n"));
        QVERIFY(write("claude", "#!/bin/sh\nexit 0\n")); QVERIFY(write("xdg-terminal-exec", "#!/bin/sh\nprintf started > '" + temporary.path().toUtf8() + "/agent-calls'\n"));
        qputenv("PATH", temporary.path().toUtf8());
        TroubleshootingDialog dialog(QJsonObject{{"app", "Fixture"}, {"missingLibrary", "/usr/lib/libfixture.dylib"}, {"missingSymbol", "_FixtureSymbol"}}); dialog.show();
        dialog.findChild<QCheckBox *>("backgroundAgent")->setChecked(false); dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true);
        dialog.findChild<QLineEdit *>("agentWorkspace")->setText(temporary.path() + "/work");
        dialog.findChild<QPushButton *>("startFixAgent")->click();
        QTRY_VERIFY(dialog.findChild<QDialog *>("existingPrDialog")); auto *box = dialog.findChild<QDialog *>("existingPrDialog");
        QVERIFY2(box->findChild<QTextBrowser *>("existingPrs")->toPlainText().contains(shown), qPrintable(box->findChild<QTextBrowser *>("existingPrs")->toPlainText()));
        QVERIFY(!QFileInfo::exists(temporary.path() + "/work"));
        QFile calls(temporary.path() + "/gh-calls"); QVERIFY(calls.open(QIODevice::ReadOnly)); const auto sent = calls.readAll();
        QVERIFY2(sent.startsWith("search issues --include-prs --owner darlinghq ") && sent.contains("-- _FixtureSymbol") && !sent.contains("/usr/lib") && !sent.contains(temporary.path().toUtf8()), sent.constData());
        box->findChild<QPushButton *>(proceed ? "startDespiteExistingPr" : "keepExistingPr")->click();
        if (proceed) QTRY_VERIFY(QFileInfo::exists(temporary.path() + "/agent-calls"));
        else { QTest::qWait(100); QVERIFY(!QFileInfo::exists(temporary.path() + "/work")); }
    }
    void troubleshootingApprovalBoundaries() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const auto previousPath = qgetenv("PATH"); const auto restore = qScopeGuard([=] { restorePath(previousPath); });
        auto write = [&](const QString &name, const QByteArray &contents) { QFile file(temporary.path() + '/' + name); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        QVERIFY(write("gh", "#!/bin/sh\nprintf '%s\\n' \"$*\" >> '" + temporary.path().toUtf8() + "/gh-calls'\ncase \"$1\" in auth) exit 0;; api) printf 'reviewed-sha\\n';; pr) printf 'https://example.invalid/pull/1\\n';; esac\n"));
        QVERIFY(write("claude", "#!/bin/sh\nexit 0\n")); QVERIFY(write("codex", "#!/bin/sh\nexit 0\n")); QVERIFY(write("opencode", "#!/bin/sh\nexit 0\n"));
        QVERIFY(write("xdg-terminal-exec", "#!/bin/sh\nprintf '%s\\n' \"$*\" > '" + temporary.path().toUtf8() + "/agent-calls'\n"));
        qputenv("PATH", temporary.path().toUtf8());
        QCOMPARE(LauncherTroubleshooting::agents(), (QStringList{"claude", "codex", "opencode"}));
        QVERIFY(LauncherTroubleshooting::agentArguments("codex", "prompt").contains("gpt-6.1-sol")); QVERIFY(LauncherTroubleshooting::agentArguments("unknown", "prompt").isEmpty());
        const QString prefix = temporary.path() + "/prefix", source = temporary.path() + "/volume"; QVERIFY(QDir().mkpath(prefix)); QVERIFY(QDir().mkpath(source));
        const QJsonObject data{{"app", "Fixture"}, {"prefix", prefix}, {"sourceVolume", source}, {"loaderOutput", "Library not loaded: /usr/lib/fixture"}};
        TroubleshootingDialog dialog(data); dialog.show(); auto *start = dialog.findChild<QPushButton *>("startFixAgent"); QVERIFY(!start->isEnabled());
        QCOMPARE(QJsonDocument::fromJson(dialog.findChild<QTextEdit *>("troubleshootingData")->toPlainText().toUtf8()).object(), data);
        QVERIFY(dialog.findChild<QLabel *>("contributionChoices")->text().contains("Local workaround"));
        QTRY_VERIFY(dialog.property("authenticated").toBool());
        dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true); QVERIFY(start->isEnabled());
        const QString workspace = temporary.path() + "/work";
        dialog.findChild<QLineEdit *>("agentWorkspace")->setText(prefix + "/forbidden"); start->click(); QVERIFY(!QFileInfo::exists(prefix + "/forbidden"));
        QVERIFY(QFile::link(prefix, temporary.path() + "/alias")); dialog.findChild<QLineEdit *>("agentWorkspace")->setText(temporary.path() + "/alias/forbidden"); start->click(); QVERIFY(!QFileInfo::exists(prefix + "/forbidden"));
        dialog.findChild<QLineEdit *>("agentWorkspace")->setText(workspace); start->click(); QTRY_VERIFY(QFileInfo::exists(temporary.path() + "/agent-calls"));
        QFile report(workspace + "/TROUBLESHOOTING.json"); QVERIFY(report.open(QIODevice::ReadOnly)); QCOMPARE(QJsonDocument::fromJson(report.readAll()).object(), data);
        QVERIFY(write("gh", "#!/bin/sh\nexit 1\n"));
        TroubleshootingDialog unauthenticated(data); unauthenticated.show();
        QTRY_VERIFY(unauthenticated.findChild<QLabel *>("troubleshootingStatus")->text().contains("not authenticated"));
        QVERIFY(!unauthenticated.property("authenticated").toBool());
    }
};
QTEST_MAIN(TroubleshootingTest)
#include "troubleshooting_test.moc"
