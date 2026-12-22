// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightly_fixture.h"
#include "prefixinit.h"
#include "safefs.h"
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

class PrefixInitTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
private slots:
    void init() {
        const QString dir = home.path() + "/" + QTest::currentTestFunction() + (QTest::currentDataTag() ? QTest::currentDataTag() : "");
        QVERIFY(QDir().mkpath(dir + "/proc")); qputenv("HOME", dir.toUtf8());
    }
    void initOutcomes_data() {
        QTest::addColumn<QByteArray>("shell"); QTest::addColumn<QByteArray>("shutdown");
        QTest::addColumn<bool>("cancel"); QTest::addColumn<QStringList>("expected");
        const QByteArray ok = "exit 0", hang = "exec /bin/sleep 3";
        const QByteArray fails = "echo '16K pages: cannot map' >&2; exit 7";
        QTest::newRow("success") << ok << ok << false << QStringList{"is ready"};
        QTest::newRow("init-fails") << fails << ok << false << QStringList{"failed (exit 7)", "16K pages", "shutdown completed", "is kept"};
        QTest::newRow("init-times-out") << hang << ok << false << QStringList{"timed out after", "shutdown completed"};
        QTest::newRow("cancelled") << hang << ok << true << QStringList{"cancelled", "shutdown completed", "is kept"};
        const QByteArray boots = "/bin/mkdir -p \"$HOME/proc/4242\"; printf 'darlingserver\\0%s\\0' \"$DPREFIX\" > \"$HOME/proc/4242/cmdline\"; " + fails;
        QTest::newRow("shutdown-fails") << boots << QByteArray("echo stuck; exit 4") << false << QStringList{"shutdown failed (exit 4)", "stuck", "is kept"};
        QTest::newRow("nothing-to-shut-down") << fails << QByteArray("exit 4") << false << QStringList{"Nothing was left running", "is kept"};
        QTest::newRow("shutdown-hangs") << fails << QByteArray("/bin/sleep 1; touch \"$DPREFIX/late\"") << false << QStringList{"shutdown timed out", "is kept"};
        QTest::newRow("shutdown-cannot-start") << QByteArray("/bin/chmod 600 \"$0\"; exit 7") << ok << false << QStringList{"Cannot start prefix shutdown", "is kept"};
    }
    void initOutcomes() {
        QFETCH(QByteArray, shell); QFETCH(QByteArray, shutdown); QFETCH(bool, cancel); QFETCH(QStringList, expected);
        const QString launcher = QDir::homePath() + "/darling", prefix = QDir::homePath() + "/prefix";
        QVERIFY(QDir().mkpath(prefix));
        QVERIFY(writeFile(launcher, fakeDarling("case \"$1\" in shell) : > \"$DPREFIX/started\"; " + shell + " ;; shutdown) " + shutdown + " ;; esac"), true));
        PrefixInit::Request request{launcher, {}, prefix};
        request.initTimeoutMs = cancel ? 60000 : 700; request.shutdownTimeoutMs = 300; request.procRoot = QDir::homePath() + "/proc";
        PrefixInit task(request);
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        if (cancel) { QTRY_VERIFY(QFileInfo::exists(prefix + "/started")); task.cancel(); }
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        const QString message = done.first().at(1).toString();
        QCOMPARE(done.first().at(0).toBool(), expected == QStringList{"is ready"});
        for (const QString &part : expected) QVERIFY2(message.contains(part), qPrintable(message));
        QCOMPARE(message.contains("still running for this prefix"), QByteArray(QTest::currentDataTag()) == "shutdown-fails");
        QVERIFY(QFileInfo(prefix).isDir()); QVERIFY(!task.isRunning());
        // A hung shutdown is not killed.
        if (expected.first() == "shutdown timed out") QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(prefix + "/late"), 5000);
        QCOMPARE(done.size(), 1);
    }
    void survivingServerIsReportedAndARunningContainerIsNotShutDown_data() {
        QTest::addColumn<bool>("before"); QTest::addColumn<QString>("serverPrefix");
        QTest::newRow("survives-shutdown") << false << "prefix";
        QTest::newRow("already-running") << true << "prefix";
        QTest::newRow("another-prefix") << false << "other";
        QTest::newRow("started-through-a-link") << true << "link";
    }
    void survivingServerIsReportedAndARunningContainerIsNotShutDown() {
        QFETCH(bool, before); QFETCH(QString, serverPrefix);
        const QString launcher = QDir::homePath() + "/darling", prefix = QDir::homePath() + "/prefix", proc = QDir::homePath() + "/proc";
        const QByteArray server = QByteArray("darlingserver") + '\0' + QFile::encodeName(QDir::homePath() + "/" + serverPrefix) + '\0' + "1000" + '\0';
        QVERIFY(QDir().mkpath(prefix));
        QVERIFY(QFile::link(prefix, QDir::homePath() + "/link"));
        QVERIFY(writeFile(QDir::homePath() + "/server", server));
        if (before) QVERIFY(writeFile(proc + "/4242/cmdline", server));
        // The fake init "starts" a server by publishing its /proc entry.
        QVERIFY(writeFile(launcher, fakeDarling("case \"$1\" in shell) /bin/mkdir -p \"$HOME/proc/4242\"; /bin/cp \"$HOME/server\" \"$HOME/proc/4242/cmdline\"; exit 1 ;; esac"), true));
        PrefixInit::Request request{launcher, {}, prefix};
        request.procRoot = proc;
        PrefixInit task(request);
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        const QString message = done.first().at(1).toString();
        QCOMPARE(message.contains("process 4242) is still running"), serverPrefix != "other");
        QFile calls(prefix + ".calls"); QVERIFY(calls.open(QIODevice::ReadOnly));
        QCOMPARE(calls.readAll().contains("shutdown "), !before);
    }
    // The files of a nightly are checked off this thread: nothing is run until that has passed.
    void aNightlyIsCheckedBeforeItIsInitialized_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"passes", "cancelled", "destroyed", "refused"}) QTest::newRow(how) << QString(how);
    }
    void aNightlyIsCheckedBeforeItIsInitialized() {
        QFETCH(QString, how);
        const QString launcher = makeNightly(fakeDarling("exit 0")), prefix = QDir::homePath() + "/prefix";
        if (how == "refused")
            QVERIFY(writeFile(QDir::homePath() + "/.darling-launcher/runtimes/" + kNightlyId + "/nightly-receipt.json", "{\"manifest_sha256\":\"abc\"}"));
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QString error;
        QVERIFY(NightlyRuntime::recordRuntime("/usr/local/bin/darling", QDir::homePath() + "/other", &error));
        const auto writable = [&] { return SafeFs::Fd(SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, &error)).fd >= 0; };
        PrefixInit::Request request{launcher, {}, prefix};
        request.procRoot = QDir::homePath() + "/proc";
        auto task = std::make_unique<PrefixInit>(request);
        QSignalSpy done(task.get(), &PrefixInit::finished), said(task.get(), &PrefixInit::checking), progress(task.get(), &PrefixInit::progress);
        // nothing is recorded for this prefix, which a start of a nightly on an initialized one would refuse
        QVERIFY(NightlyRuntime::recordRuntime(launcher, prefix, &error));
        HeldWorkers workers;
        task->start();
        QCOMPARE(said.size(), 1);
        QVERIFY(said.first().first().toString().contains(kNightlyId));
        QVERIFY(task->isRunning() && done.isEmpty() && progress.isEmpty());
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
        QVERIFY(!writable()); // held from before the check
        if (how == "cancelled") {
            task->cancel();
            QCOMPARE(done.size(), 1);
            QVERIFY(done.first().at(1).toString().contains("Nothing was started"));
        }
        if (how == "destroyed") task.reset();
        workers.release();
        if (how == "destroyed") {
            QTest::qWait(50);
            QVERIFY(writable());
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
            QTRY_VERIFY(writable());
        }
        if (how == "passes") QVERIFY2(done.first().at(0).toBool(), qPrintable(done.first().at(1).toString()));
        if (how == "refused") QVERIFY2(!done.first().at(0).toBool() && done.first().at(1).toString().contains("cannot be read"), qPrintable(done.first().at(1).toString()));
        QFile calls(prefix + ".calls");
        const QByteArray ran = calls.open(QIODevice::ReadOnly) ? calls.readAll() : QByteArray();
        QCOMPARE(ran.contains("shell "), how == "passes");
        QVERIFY(!ran.contains("shutdown "));
    }
    // A new, empty folder that someone else sets up while the check runs is not recorded over.
    void aPrefixSetUpElsewhereDuringTheCheckIsLeftAlone() {
        const QString launcher = makeNightly(fakeDarling("exit 0")), prefix = QDir::homePath() + "/prefix";
        QVERIFY(QDir().mkpath(prefix));
        PrefixInit::Request request{launcher, {}, prefix};
        request.procRoot = QDir::homePath() + "/proc";
        PrefixInit task(request);
        QSignalSpy done(&task, &PrefixInit::finished);
        HeldWorkers workers;
        task.start();
        QString error;
        QVERIFY(QDir().mkpath(prefix + "/private/etc") && NightlyRuntime::recordRuntime("/usr/local/bin/darling", prefix, &error));
        workers.release();
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        QVERIFY2(!done.first().at(0).toBool() && done.first().at(1).toString().startsWith("Prefix needs update"), qPrintable(done.first().at(1).toString()));
        QCOMPARE(NightlyRuntime::recordedLauncher(prefix), QString("/usr/local/bin/darling"));
        QFile calls(prefix + ".calls"); QVERIFY(calls.open(QIODevice::ReadOnly));
        QVERIFY(!calls.readAll().contains("shell "));
    }
    void cancelEndsEvenWhenTheLauncherSurvivesTheKill() {
        const QString launcher = QDir::homePath() + "/darling", prefix = QDir::homePath() + "/prefix";
        QVERIFY(QDir().mkpath(prefix));
        QVERIFY(writeFile(launcher, fakeDarling("case \"$1\" in shell) : > \"$DPREFIX/started\"; exec /bin/sleep 8 ;; esac"), true));
        PrefixInit::Request request{launcher, {}, prefix};
        request.procRoot = QDir::homePath() + "/proc"; request.killGraceMs = 200;
        request.kill = [](QProcess *) {};
        PrefixInit task(request);
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QTRY_VERIFY(QFileInfo::exists(prefix + "/started"));
        task.cancel();
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 3000);
        QVERIFY2(done.first().at(1).toString().contains("did not exit when killed"), qPrintable(done.first().at(1).toString()));
        QVERIFY(!task.isRunning());
    }
    void anUnusableNightlyStartsNothing() {
        const QString launcher = makeNightly(fakeDarling("exit 0", "boot impossible"));
        const QString prefix = NightlyRuntime::sharedPrefix();
        QVERIFY(QDir().mkpath(prefix));
        PrefixInit task({launcher, {}, prefix});
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000); QVERIFY(done.first().at(1).toString().contains("boot impossible"));
        QFile calls(prefix + ".calls"); QVERIFY(calls.open(QIODevice::ReadOnly));
        QCOMPARE(calls.readAll(), QByteArray("status rootless=1 nonroot=unset\n"));
        QVERIFY(!NightlyRuntime::prefixUpdate("/usr/bin/darling", prefix).needed()); // nothing started, nothing recorded
    }
    void aFolderWithOtherFilesIsRefusedAndLeftAlone() {
        const QString launcher = makeNightly(fakeDarling("exit 0", QByteArray(kStatusOk).replace("\"empty\"", "\"uninitialized\"")));
        const QString prefix = QDir::homePath() + "/documents";
        QVERIFY(writeFile(prefix + "/thesis", "mine"));
        PrefixInit task({launcher, {}, prefix});
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000); QVERIFY(done.first().at(1).toString().contains("not empty"));
        QCOMPARE(QDir(prefix).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{"thesis"});
    }
    void aPrefixThatNeedsAnUpdateIsNotInitialized() {
        const QString launcher = makeNightly(fakeDarling("exit 0"));
        const QString prefix = NightlyRuntime::sharedPrefix();
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        PrefixInit task({launcher, {}, prefix});
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QCOMPARE(done.size(), 1); QVERIFY(done.first().at(1).toString().startsWith("Prefix needs update"));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
    }
};
QTEST_GUILESS_MAIN(PrefixInitTest)
#include "prefixinit_test.moc"
