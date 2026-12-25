// SPDX-License-Identifier: GPL-3.0-or-later
// The tool and the terminal are shell scripts made here; the real keyring and bus are never asked.
#include "ipatoolrun.h"
#include "log.h"
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>

using namespace IpaTool;

static QByteArray content(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// Records its arguments in <path>.args, then runs `body`.
struct Fake {
    QTemporaryDir dir;
    const QString path = dir.filePath("tool");
    explicit Fake(const QByteArray &body) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) return;
        f.write("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$0.args\"\n" + body + "\n");
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    QStringList args() const { return QString::fromUtf8(content(path + ".args")).split('\n', Qt::SkipEmptyParts); }
    // The process that `body` wrote into <path>.child is running.
    bool childRuns() const {
        const QByteArray pid = content(path + ".child").trimmed();
        const QByteArray stat = content("/proc/" + QString::fromLatin1(pid) + "/stat");
        return !pid.isEmpty() && !stat.isEmpty() && !stat.contains(") Z");
    }
};
static const QByteArray kSleepWithChild = "sleep 60 &\necho $! > \"$0.child\"\nwait";

struct Run {
    Runner runner;
    QList<Reply> replies;
    Reply failure;
    Run(const QString &tool, int timeoutMs = 20000, int stallMs = 20000) : runner({tool, timeoutMs, stallMs, 50}) {
        QObject::connect(&runner, &Runner::finished, &runner, [this](const Reply &r) { replies << r; });
    }
};

class IpaToolRunTest : public QObject {
    Q_OBJECT
private slots:
    void runsWithTheArgumentsAndKeepsTheAccountOutOfTheLog() {
        Fake tool("echo '{\"email\":\"someone@example.invalid\",\"success\":true}'");
        Run run(tool.path);
        QVERIFY(run.runner.start(Command::authInfo(), &run.failure));
        QTRY_COMPARE(run.replies.size(), 1);
        QCOMPARE(run.replies[0].state, State::Ready);
        QCOMPARE(run.replies[0].email, QString("someone@example.invalid"));
        QCOMPARE(tool.args(), Command::authInfo().arguments());
        QVERIFY(content(LauncherLog::path()).contains("auth info"));
        QVERIFY(!content(LauncherLog::path()).contains("someone@"));
    }
    void toolMissing() {
        Fake damaged("");
        QFile file(damaged.path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("\x7f" "ELF cut off");
        file.close();
        Run broken(damaged.path);
        QVERIFY(!broken.runner.start(Command::authInfo(), &broken.failure));
        QCOMPARE(broken.failure.state, State::ToolMissing);
        Run run("/nonexistent/ipatool");
        QVERIFY(!run.runner.start(Command::authInfo(), &run.failure));
        QCOMPARE(run.failure.state, State::ToolMissing);
        Run none("/bin/true");
        QVERIFY(!none.runner.start(Command(), &none.failure));
    }
    void cancelEndsTheWholeGroup() {
        Fake tool(kSleepWithChild);
        Run run(tool.path);
        QVERIFY(run.runner.start(Command::authInfo(), &run.failure));
        QVERIFY(!run.runner.start(Command::authInfo(), &run.failure)); // one at a time
        QTRY_VERIFY(tool.childRuns());
        run.runner.cancel();
        QTRY_VERIFY(!tool.childRuns());
        QVERIFY(run.replies.isEmpty());
    }
    void limits() {
        Fake slow(kSleepWithChild);
        Run run(slow.path, 1500);
        QVERIFY(run.runner.start(Command::authInfo(), &run.failure));
        QTRY_VERIFY(slow.childRuns());
        QTRY_COMPARE(run.replies.size(), 1);
        QVERIFY(run.replies[0].message.contains("in time"));
        QTRY_VERIFY(!slow.childRuns());
        Fake loud("exec yes");
        Run flood(loud.path);
        QVERIFY(flood.runner.start(Command::authInfo(), &flood.failure));
        QTRY_COMPARE(flood.replies.size(), 1);
        QVERIFY(flood.replies[0].message.contains("too much"));
    }
    void downloadIsStoppedByAStallNotByTheTimeLimit() {
        QTemporaryDir staging;
        StoreSearch::App app;
        app.id = 1; app.bundleId = "a.b"; app.price = 0;
        Command download; QString error;
        QVERIFY(Command::download(app, Platform::IPad, false, staging.path(), &download, &error));
        const QByteArray file = staging.filePath("a.ipa").toUtf8();
        // Grows for longer than both limits, then ends well.
        Fake growing("for i in 1 2 3 4 5 6 7 8; do echo x >> '" + file + "'; sleep 0.25; done\n"
                     "echo '{\"output\":\"" + file + "\",\"success\":true}'");
        Run run(growing.path, 500, 1200);
        QSignalSpy progress(&run.runner, &Runner::progress);
        QVERIFY(run.runner.start(download, &run.failure));
        QTRY_COMPARE_WITH_TIMEOUT(run.replies.size(), 1, 20000);
        QCOMPARE(run.replies[0].state, State::Ready);
        QVERIFY(!progress.isEmpty());
        Fake stuck(kSleepWithChild);
        Run stall(stuck.path, 20000, 1500);
        QVERIFY(stall.runner.start(download, &stall.failure));
        QTRY_VERIFY(stuck.childRuns());
        QTRY_COMPARE(stall.replies.size(), 1);
        QVERIFY(stall.replies[0].message.contains("progress"));
        QTRY_VERIFY(!stuck.childRuns());
    }
    void signInOpensATerminalOnlyWithAKeyring() {
        Fake tool(""), terminal("");
        QString error = "not called";
        const auto done = [&](const QString &e) { error = e; };
        const KeyringCheck none = [](QObject *, std::function<void(const QString &)> d) { d("no service"); };
        const KeyringCheck fine = [](QObject *, std::function<void(const QString &)> d) { d({}); };
        signIn(tool.path, none, this, done, terminal.path);
        QVERIFY(error.contains("keyring"));
        QTest::qWait(300);
        QVERIFY(!QFile::exists(terminal.path + ".args"));
        signIn(tool.path, fine, this, done, terminal.path);
        QCOMPARE(error, QString());
        QTRY_COMPARE(terminal.args(), QStringList({"--hold", "--", tool.path, "auth", "login"}));
    }
    void unreachableBusIsNoKeyring() {
        QString error;
        secretServiceCheck("unix:path=/nonexistent/bus")(this, [&](const QString &e) { error = e; });
        QTRY_VERIFY(!error.isEmpty());
    }
};

QTEST_GUILESS_MAIN(IpaToolRunTest)
#include "ipatoolrun_test.moc"
