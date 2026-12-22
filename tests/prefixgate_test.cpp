// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "nightly_fixture.h"
#include "prefixgate.h"
#include "prefixinit.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>
#include <memory>
#include <sys/wait.h>
#include <unistd.h>

namespace {
const QString kLock = ".darling-launcher/lock";
const QString kJournal = ".darling-launcher/updates/20261222-1/journal.json";

// Whether a writer could take the prefix now.
bool writable(const QString &prefix) {
    QString error;
    const SafeFs::Fd lock(SafeFs::lockFile(prefix, kLock, 0755, &error));
    return lock.fd >= 0;
}
}

class PrefixGateTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
    QString prefix, proc;
private slots:
    void init() {
        const QString dir = home.path() + "/" + QTest::currentTestFunction() + (QTest::currentDataTag() ? QTest::currentDataTag() : "");
        prefix = dir + "/prefix"; proc = dir + "/proc";
        QVERIFY(QDir().mkpath(prefix + "/private/etc") && QDir().mkpath(proc));
        qputenv("HOME", dir.toUtf8());
        PrefixState::systemProcFs().procRoot = proc;
    }
    void anUnfinishedOrUnreadableJournalRefuses_data() {
        QTest::addColumn<QByteArray>("journal"); QTest::addColumn<bool>("refused");
        QTest::newRow("applying") << QByteArray(R"({"state":"applying"})") << true;
        QTest::newRow("needs a decision") << QByteArray(R"({"state":"rollback-needs-decision"})") << true;
        QTest::newRow("no state") << QByteArray("{}") << true;
        QTest::newRow("cut short") << QByteArray("{\"state\":\"commit") << true;
        QTest::newRow("empty") << QByteArray("") << true;
        QTest::newRow("committed") << QByteArray(R"({"state":"committed"})") << false;
        QTest::newRow("rolled back") << QByteArray(R"({"state":"rolled-back"})") << false;
    }
    void anUnfinishedOrUnreadableJournalRefuses() {
        QFETCH(QByteArray, journal); QFETCH(bool, refused);
        QVERIFY(writeFile(prefix + "/" + kJournal, journal));
        PrefixGate::Start gate; QString error;
        QCOMPARE(gate.open(prefix, &error), !refused);
        QCOMPARE(gate.held(), !refused);
        QCOMPARE(PrefixGate::openJournal(prefix), refused ? kJournal : QString());
        if (refused) QVERIFY2(error.contains(kJournal) && writable(prefix), qPrintable(error));
    }
    void aJournalThatCannotBeOpenedRefuses_data() {
        QTest::addColumn<QString>("kind");
        for (const char *kind : {"no permission", "symlink", "folder", "linked run", "updates is a file", "updates is a link",
                                 "updates is a dangling link"}) QTest::newRow(kind) << QString(kind);
    }
    void aJournalThatCannotBeOpenedRefuses() {
        QFETCH(QString, kind);
        const QString journal = prefix + "/" + kJournal, done = home.path() + "/done.json";
        QVERIFY(writeFile(done, R"({"state":"committed"})"));
        const QString updates = prefix + "/.darling-launcher/updates";
        if (kind == "updates is a file") QVERIFY(writeFile(updates, "x"));
        else if (kind.startsWith("updates is a")) {
            QVERIFY(QDir().mkpath(prefix + "/.darling-launcher"));
            QVERIFY(QFile::link(home.path() + (kind.contains("dangling") ? "/nowhere" : ""), updates));
        }
        else if (kind == "linked run") QVERIFY(QDir().mkpath(updates) && QFile::link(home.path(), updates + "/1"));
        else if (kind == "folder") QVERIFY(QDir().mkpath(journal));
        else if (kind == "symlink") QVERIFY(QDir().mkpath(QFileInfo(journal).path()) && QFile::link(done, journal));
        else {
            if (::geteuid() == 0) QSKIP("root reads every file");
            QVERIFY(writeFile(journal, R"({"state":"committed"})") && QFile::setPermissions(journal, {}));
        }
        PrefixGate::Start gate; QString error;
        QVERIFY(!gate.open(prefix, &error));
        QVERIFY2(error.contains(prefix + "/.darling-launcher/updates") && error.contains("did not finish"), qPrintable(error));
    }
    void strayFilesAmongTheUpdatesAreIgnored() {
        QVERIFY(writeFile(prefix + "/.darling-launcher/updates/.DS_Store", "x"));
        PrefixGate::Start gate; QString error;
        QVERIFY2(gate.open(prefix, &error), qPrintable(error));
    }
    void aLockThatCannotBeUsedIsNotBlamedOnAChange() {
        QVERIFY(QDir().mkpath(prefix + "/elsewhere") && QFile::link(prefix + "/elsewhere", prefix + "/.darling-launcher"));
        PrefixGate::Start gate; QString error;
        QVERIFY(!gate.open(prefix, &error));
        QVERIFY2(error.contains(prefix + "/.darling-launcher/lock cannot be used") && !error.contains("changing"), qPrintable(error));
    }
    void aWriterRefusesStartsAndStartsDoNotRefuseEachOther() {
        QString error;
        SafeFs::Fd writer(SafeFs::lockFile(prefix, kLock, 0755, &error));
        QVERIFY(writer.fd >= 0);
        PrefixGate::Start first, second;
        QVERIFY(!first.open(prefix, &error));
        QVERIFY2(error.contains("holds " + kLock), qPrintable(error));
        ::close(writer.release());
        QVERIFY2(first.open(prefix, &error), qPrintable(error));
        QVERIFY2(second.open(prefix, &error), qPrintable(error));
        first.unlock();
        QVERIFY(!writable(prefix));
        second.unlock();
        QVERIFY(writable(prefix));
    }
    void nothingIsCreatedInAnUninitializedPrefix() {
        QVERIFY(QDir(prefix + "/private").removeRecursively());
        PrefixGate::Start gate; QString error;
        QVERIFY2(gate.open(prefix, &error) && !gate.held(), qPrintable(error));
        QVERIFY(QDir(prefix).isEmpty());
        QVERIFY(gate.open(prefix + "/missing", &error));
        QVERIFY(!QFileInfo::exists(prefix + "/missing"));
        // An import that is under way there made the lock itself, and it counts.
        const SafeFs::Fd writer(SafeFs::lockFile(prefix, kLock, 0755, &error));
        QVERIFY(!gate.open(prefix, &error));
    }
    void theLockIsKeptUntilTheServerIsSeen() {
        auto *gate = new PrefixGate::Start; QString error;
        QVERIFY(gate->open(prefix, &error));
        QProcess process;
        gate->follow(&process);
        process.start("/bin/sleep", {"20"});
        QVERIFY(process.waitForStarted());
        QTest::qWait(300);
        QVERIFY(!writable(prefix));
        QVERIFY(writeFile(proc + "/4242/comm", "darlingserver\n") && writeFile(prefix + "/.init.pid", "4242"));
        QTRY_VERIFY_WITH_TIMEOUT(writable(prefix), 3000);
        QCOMPARE(process.state(), QProcess::Running); // and the running child holds no copy of the lock
        process.kill(); process.waitForFinished();
    }
    void theLockIsDroppedWhenTheStartEnds_data() {
        QTest::addColumn<QString>("program");
        QTest::newRow("exits") << "/bin/true";
        QTest::newRow("cannot start") << "/nonexistent/darling";
    }
    void theLockIsDroppedWhenTheStartEnds() {
        QFETCH(QString, program);
        auto *gate = new PrefixGate::Start; QString error;
        QVERIFY(gate->open(prefix, &error));
        QProcess process;
        gate->follow(&process);
        process.start(program, {});
        QTRY_VERIFY_WITH_TIMEOUT(writable(prefix), 3000);
    }
    void theLockDiesWithTheLauncher() {
        int ready[2];
        QCOMPARE(::pipe(ready), 0);
        const pid_t launcher = ::fork();
        QVERIFY(launcher >= 0);
        if (launcher == 0) {
            PrefixGate::Start gate; QString error;
            const char ok = gate.open(prefix, &error) ? 1 : 0;
            if (::write(ready[1], &ok, 1) == 1) ::pause();
            ::_exit(1);
        }
        char ok = 0;
        QCOMPARE(::read(ready[0], &ok, 1), ssize_t(1));
        const bool heldWhileAlive = !writable(prefix);
        ::kill(launcher, SIGKILL);
        ::waitpid(launcher, nullptr, 0);
        ::close(ready[0]); ::close(ready[1]);
        QVERIFY(ok && heldWhileAlive);
        QVERIFY(writable(prefix));
    }
    void prefixInitializationRefusesAnOpenJournal() {
        const QString launcher = home.path() + "/darling";
        QVERIFY(writeFile(launcher, fakeDarling("exit 0"), true));
        QVERIFY(writeFile(prefix + "/" + kJournal, R"({"state":"applying"})"));
        PrefixInit task({launcher, {}, prefix});
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QCOMPARE(done.size(), 1);
        QVERIFY2(done.first().at(1).toString().contains("did not finish"), qPrintable(done.first().at(1).toString()));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
    }
    void prefixInitializationHoldsTheLockWhileDarlingRuns() {
        const QString launcher = home.path() + "/darling";
        QVERIFY(writeFile(launcher, fakeDarling(": > \"$DPREFIX/started\"; exec /bin/sleep 1"), true));
        PrefixInit task({launcher, {}, prefix});
        QSignalSpy done(&task, &PrefixInit::finished);
        task.start();
        QTRY_VERIFY(QFileInfo::exists(prefix + "/started"));
        QVERIFY(!writable(prefix));
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        QVERIFY(writable(prefix));
    }
    void maintenanceStartsAreRefusedAndRepairStopsNothing() {
        const QString launcher = home.path() + "/darling";
        QVERIFY(writeFile(launcher, fakeDarling("exit 0"), true));
        QVERIFY(writeFile(prefix + "/" + kJournal, R"({"state":"applying"})"));
        for (const auto &check : LauncherCore::checkPrefix(launcher, {}, prefix)) QVERIFY2(!check.ok && check.detail.startsWith("Nothing was started: "), qPrintable(check.detail));
        const auto repair = LauncherCore::repairPrefix(launcher, {}, prefix);
        QCOMPARE(repair.size(), 1);
        QVERIFY2(repair.first().detail.contains("did not finish"), qPrintable(repair.first().detail));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
    }
    void aMaintenanceStartHoldsTheLockWhileDarlingRuns() {
        const QString launcher = home.path() + "/darling";
        // The fake writer is darling itself. flock exits 1 for a taken lock; anything else, a missing flock too, fails.
        QVERIFY(writeFile(launcher, fakeDarling("/usr/bin/flock -n -x \"$DPREFIX/.darling-launcher/lock\" /bin/true; echo $? >> \"$DPREFIX/flock\""), true));
        QVERIFY(!LauncherCore::checkPrefix(launcher, {}, prefix).isEmpty());
        QFile results(prefix + "/flock"); QVERIFY(results.open(QIODevice::ReadOnly));
        const QByteArray codes = results.readAll();
        QCOMPARE(codes, QByteArray("1\n").repeated(codes.count('\n')));
        QVERIFY(!codes.isEmpty() && writable(prefix));
    }
    void aMaintenanceStartLetsGoWhenTheServerIsSeen() {
        const QString launcher = home.path() + "/darling";
        const QByteArray server = QFile::encodeName(proc + "/4242");
        // The fake brings up a server and stays until a writer gets the lock, for at most five seconds.
        QVERIFY(writeFile(launcher, fakeDarling("/bin/mkdir -p '" + server + "'; echo darlingserver > '" + server + "/comm'; echo 4242 > \"$DPREFIX/.init.pid\"\n"
            "for i in $(/usr/bin/seq 50); do /usr/bin/flock -n -x \"$DPREFIX/.darling-launcher/lock\" /bin/true && { : > \"$DPREFIX/released\"; break; }; /bin/sleep 0.1; done"), true));
        QVERIFY(!LauncherCore::checkPrefix(launcher, {}, prefix).isEmpty());
        QVERIFY(QFileInfo::exists(prefix + "/released"));
    }
};
QTEST_GUILESS_MAIN(PrefixGateTest)
#include "prefixgate_test.moc"
