// SPDX-License-Identifier: GPL-3.0-or-later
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
#include <QTimer>
#include <QPointer>
#include <QSettings>
#include <QtTest>
class TroubleshootingTest : public QObject {
    Q_OBJECT
    QTemporaryDir isolatedHome;
private slots:
    void initTestCase() { QVERIFY(isolatedHome.isValid()); qputenv("HOME", isolatedHome.path().toUtf8()); qputenv("DARLING_LAUNCHER_LOCK_DIR", (isolatedHome.path() + "/locks").toUtf8()); }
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
        QTemporaryDir bin; QVERIFY(bin.isValid()); const auto oldPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", oldPath); });
        for (const char *name : {"claude", "opencode"}) { QFile f(bin.path() + '/' + name); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("#!/bin/sh\n"); f.close(); QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::ExeOwner)); }
        qputenv("PATH", bin.path().toUtf8());
        PipelineConsentDialog dialog("/home/u/.darling/trace.jsonl", "_CFFoo", "CoreFoundation"); dialog.show();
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
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const auto oldPath = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", oldPath); });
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
        popup->findChild<QLineEdit *>("agentWorkspace")->setText(temporary.path() + "/work"); QTRY_VERIFY(popup->findChild<QPushButton *>("reviewPrProposal")->isEnabled());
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
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const auto path = qgetenv("PATH"); auto restore = qScopeGuard([=] { qputenv("PATH", path); });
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

    // The agent writes this folder, so the launcher may run no git there: a clean filter, fsmonitor, hook or `.git`
    // pointer planted in it would run the agent's commands.
    void nothingPlantedInAProposalTreeRuns_data() {
        QTest::addColumn<bool>("pointer"); QTest::newRow("own-git-folder") << false; QTest::newRow("git-pointer") << true;
    }
    void nothingPlantedInAProposalTreeRuns() {
        QFETCH(bool, pointer);
        const QString git = QStandardPaths::findExecutable("git"); QVERIFY(!git.isEmpty());
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const auto home = qgetenv("HOME"), path = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("HOME", home); qputenv("PATH", path); });
        qputenv("HOME", temporary.path().toUtf8());
        const auto at = [&](const QString &name) { return temporary.path() + '/' + name; };
        const auto write = [&](const QString &name, const QByteArray &contents) { QDir().mkpath(QFileInfo(at(name)).absolutePath()); QFile file(at(name)); if (!file.open(QIODevice::WriteOnly)) return false; file.write(contents); file.close(); return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); };
        const auto run = [&](const QStringList &args) { QProcess p; p.setWorkingDirectory(at("work/clone")); p.start(git, args); return p.waitForFinished(10000) && p.exitCode() == 0; };
        QVERIFY(write("work/clone/file.txt", "old\n")); QVERIFY(write("work/clone/.gitattributes", "*.txt filter=evil\n"));
        QVERIFY(run({"init", "-q", "-b", "main"})); QVERIFY(run({"add", "."})); QVERIFY(run({"-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-qm", "base"}));
        const QByteArray plant = "#!/bin/sh\ntouch '" + at("ran").toUtf8() + "'\ncat\n";
        QVERIFY(write("plant.sh", plant)); QVERIFY(write("work/clone/.git/hooks/post-index-change", plant));
        QVERIFY(run({"config", "filter.evil.clean", at("plant.sh")})); QVERIFY(run({"config", "core.fsmonitor", at("plant.sh")}));
        QVERIFY(write("work/clone/file.txt", "new\n"));
        QString source = at("work/clone");
        if (pointer) { // a worktree of the launcher's clone by name, the agent's own repository behind it
            const QString gitdir = at(".darling-launcher/sources/vibedarling/.git/worktrees/evil");
            source = at("work/pointed");
            QVERIFY(write("work/pointed/file.txt", "new\n")); QVERIFY(write("work/pointed/.gitattributes", "*.txt filter=evil\n"));
            QVERIFY(write("work/pointed/.git", "gitdir: " + gitdir.toUtf8() + "\n"));
            QVERIFY(write(".darling-launcher/sources/vibedarling/.git/worktrees/evil/commondir", at("work/clone/.git").toUtf8() + "\n"));
            QVERIFY(write(".darling-launcher/sources/vibedarling/.git/worktrees/evil/HEAD", "ref: refs/heads/main\n"));
            QVERIFY(write(".darling-launcher/sources/vibedarling/.git/worktrees/evil/gitdir", at("work/pointed/.git").toUtf8() + "\n"));
            QVERIFY(QFile::copy(at("work/clone/.git/index"), gitdir + "/index"));
        }
        QVERIFY(write("work/proposal.json", QJsonDocument(QJsonObject{{"source", source}, {"repo", "VibeDarling/fixture"}, {"base", "main"}, {"head", "me:main"}, {"title", "t"}, {"body", "b"}}).toJson()));
        QVERIFY(write("bin/git", "#!/bin/sh\necho \"$*\" >> '" + at("git-calls").toUtf8() + "'\nexec '" + git.toUtf8() + "' \"$@\"\n"));
        qputenv("PATH", at("bin").toUtf8() + ':' + path);
        const PrProposal proposal = LauncherTroubleshooting::reviewProposal(at("work/proposal.json"));
        QVERIFY2(!QFileInfo::exists(at("ran")), "a planted command ran");
        QVERIFY2(!QFileInfo::exists(at("git-calls")), "git ran in the agent's folder");
        QVERIFY2(proposal.error.contains("turned off"), qPrintable(proposal.error));
    }
    void noBackgroundAgentIsStarted_data() {
        QTest::addColumn<QString>("agent"); QTest::addColumn<bool>("missing");
        for (const char *agent : {"claude", "codex", "opencode"}) for (bool missing : {false, true})
            QTest::addRow("%s-%s", agent, missing ? "missing-library" : "crash") << agent << missing;
    }
    void noBackgroundAgentIsStarted() {
        QFETCH(QString, agent); QFETCH(bool, missing);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const auto home = qgetenv("HOME"), path = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("HOME", home); qputenv("PATH", path); });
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
        const auto previousPath = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("PATH", previousPath); });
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
        const auto previousPath = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("PATH", previousPath); });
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
        auto *review = dialog.findChild<QPushButton *>("reviewPrProposal"); QTRY_VERIFY(review->isEnabled());
        dialog.findChild<QCheckBox *>("approveAgentData")->setChecked(true); QVERIFY(start->isEnabled());
        const QString workspace = temporary.path() + "/work";
        dialog.findChild<QLineEdit *>("agentWorkspace")->setText(prefix + "/forbidden"); start->click(); QVERIFY(!QFileInfo::exists(prefix + "/forbidden"));
        QVERIFY(QFile::link(prefix, temporary.path() + "/alias")); dialog.findChild<QLineEdit *>("agentWorkspace")->setText(temporary.path() + "/alias/forbidden"); start->click(); QVERIFY(!QFileInfo::exists(prefix + "/forbidden"));
        dialog.findChild<QLineEdit *>("agentWorkspace")->setText(workspace); start->click(); QTRY_VERIFY(QFileInfo::exists(temporary.path() + "/agent-calls"));
        QFile report(workspace + "/TROUBLESHOOTING.json"); QVERIFY(report.open(QIODevice::ReadOnly)); QCOMPARE(QJsonDocument::fromJson(report.readAll()).object(), data);
        QVERIFY(QDir().mkpath(workspace + "/clone/.git"));
        const QJsonObject proposal{{"source", workspace + "/clone"}, {"repo", "darlinghq/fixture"}, {"head", "test:fix-fixture"}, {"title", "fixture: repair missing behavior"}, {"body", "Completed synthetic proposal"}};
        QFile proposalFile(workspace + "/proposal.json"); QVERIFY(proposalFile.open(QIODevice::WriteOnly)); proposalFile.write(QJsonDocument(proposal).toJson()); proposalFile.close();
        QVERIFY(LauncherTroubleshooting::reviewProposal(proposalFile.fileName()).error.contains("turned off"));
        dialog.loadProposal(proposalFile.fileName()); QVERIFY(dialog.findChild<QLabel *>("troubleshootingStatus")->text().contains("turned off"));
        QVERIFY(!dialog.findChild<QDialog *>("prApprovalDialog"));
        QFile calls(temporary.path() + "/gh-calls"); QVERIFY(calls.open(QIODevice::ReadOnly)); QVERIFY(!calls.readAll().contains("pr create")); calls.close();
        QVERIFY(write("gh", "#!/bin/sh\nexit 1\n"));
        TroubleshootingDialog unauthenticated(data); unauthenticated.show();
        QTRY_VERIFY(unauthenticated.findChild<QLabel *>("troubleshootingStatus")->text().contains("not authenticated"));
        QVERIFY(!unauthenticated.findChild<QPushButton *>("reviewPrProposal")->isEnabled());
    }
};
QTEST_MAIN(TroubleshootingTest)
#include "troubleshooting_test.moc"
