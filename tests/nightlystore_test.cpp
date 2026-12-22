// SPDX-License-Identifier: GPL-3.0-or-later
#include "discovery.h"
#include "nightlystore.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>
#include <memory>
#include <sys/stat.h>

using namespace NightlyStore;
static const QString kA = "nightly-20260101-aaaaaaaaaa", kB = "nightly-20260102-bbbbbbbbbb", kC = "nightly-20260103-cccccccccc";
static void put(const QString &path, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
}
static QByteArray receipt(const QString &id) { return "{\"date\":\"" + id.section('-', 1, 1).toUtf8() + "\",\"commit\":\"" + id.section('-', 2).toUtf8() + "\",\"unpacked_bytes\":7}"; }
static void install(const QString &dir, const QString &id) { put(dir + "/nightly-receipt.json", receipt(id)); put(dir + "/opt/darling/bin/darling"); }

class NightlyStoreTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
    std::unique_ptr<QTemporaryDir> proc, outside;
    QString data, runtimes, runtime, prefix, report, error;
    bool removeA(const Hooks &hooks = {}, bool confirmed = true) { return NightlyStore::remove(data, kA, confirmed, &report, &error, proc->path(), hooks); }
    void refused(const char *why, const Hooks &hooks = {}) {
        QVERIFY2(!removeA(hooks), qPrintable(report));
        QVERIFY2(error.contains(why), qPrintable(error));
        QVERIFY(QFileInfo::exists(runtime + "/opt/darling/bin/darling") && !QFileInfo::exists(runtime + "/.launcher-removing"));
    }
    QString trashFor(const QString &id, const QByteArray &marker) {
        const QString trash = runtimes + "/.trash-" + id + "-1f";
        put(trash + "/opt/f");
        if (!marker.isEmpty()) put(trash + "/.launcher-removing", marker);
        return trash;
    }
    // An empty exe makes readlink fail with EINVAL, standing in for a process we may not inspect.
    void process(const QString &exe, const QByteArray &comm) {
        QDir().mkpath(proc->path() + "/7");
        if (!comm.isEmpty()) put(proc->path() + "/7/comm", comm + "\n");
        if (exe.isEmpty()) put(proc->path() + "/7/exe"); else QVERIFY(QFile::link(exe, proc->path() + "/7/exe"));
    }
    Installed first() { return installed(data, proc->path()).value(0); }
    QByteArray launcher(int expected, const QStringList &args) {
        QProcess process;
        process.start(LAUNCHER_BIN, args);
        if (!process.waitForFinished(30000) || process.exitCode() != expected) return "exit " + QByteArray::number(process.exitCode()) + process.readAllStandardError();
        return process.readAllStandardOutput() + process.readAllStandardError();
    }
private slots:
    void initTestCase() { qputenv("HOME", home.path().toUtf8()); qunsetenv("XDG_CONFIG_HOME"); }
    void init() {
        data = LauncherDiscovery::dataRoot(); runtimes = data + "/runtimes"; runtime = runtimes + "/" + kA; prefix = data + "/prefixes/" + kA;
        QDir(data).removeRecursively(); QSettings("cristim", "darling-launcher").clear();
        proc.reset(new QTemporaryDir); outside.reset(new QTemporaryDir);
        put(proc->path() + "/self/mountinfo", ""); QDir().mkpath(proc->path() + "/1");
        install(runtime, kA); put(prefix + "/Users/me/doc");
    }
    void listsOnlyReceiptsThatMatchTheId_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::newRow("empty") << QByteArray("{}");
        QTest::newRow("broken") << QByteArray("{");
        QTest::newRow("date") << receipt(kA).replace("20260101", "20260102");
        QTest::newRow("commit") << receipt(kB).replace("20260102", "20260101");
    }
    void listsOnlyReceiptsThatMatchTheId() {
        QCOMPARE(installed(data, proc->path()).size(), 1);
        QFETCH(QByteArray, json);
        put(runtime + "/nightly-receipt.json", json);
        QVERIFY(installed(data, proc->path()).isEmpty());
    }
    void reportsWhatHoldsAndRuns() {
        // The receipt's size, not what a walk of the tree would find.
        put(runtime + "/opt/large", QByteArray(100000, 'x'));
        QVERIFY(first().hold == Hold::None && first().running == Running::No);
        QCOMPARE(first().bytes, qint64(7));
        put(data + "/prefix-records/0.json", "{\"prefix\":\"" + prefix.toUtf8() + "\",\"launcher\":\"" + runtime.toUtf8() + "/x\"}");
        QVERIFY(first().hold == Hold::Recorded);
        QSettings("cristim", "darling-launcher").setValue("runtimeRoot", runtime + "/opt/darling");
        QVERIFY(first().hold == Hold::Selected);
        process(runtime + "/opt/darling/bin/darling", "x");
        QVERIFY(first().running == Running::Yes);
    }
    void anUnreachablePrefixHoldsWhatItsRecordNames_data() {
        QTest::addColumn<bool>("mountPointLeft"); QTest::addColumn<QString>("launcher"); QTest::addColumn<int>("expected");
        for (bool left : {true, false}) {
            const char *disk = left ? "empty" : "gone";
            QTest::addRow("%s-no-record", disk) << left << QString() << int(Hold::Unknown);
            QTest::addRow("%s-silent-record", disk) << left << QString("") << int(Hold::Unknown);
            QTest::addRow("%s-other-runtime", disk) << left << QString("/other") << int(Hold::None);
            QTest::addRow("%s-this-runtime", disk) << left << QString("this") << int(Hold::Recorded);
        }
    }
    void anUnreachablePrefixHoldsWhatItsRecordNames() {
        QFETCH(bool, mountPointLeft); QFETCH(QString, launcher); QFETCH(int, expected);
        const QString disk = outside->path() + "/disk";
        if (mountPointLeft) QVERIFY(QDir().mkdir(disk));
        QSettings("cristim", "darling-launcher").setValue("knownPrefixes", QStringList{disk});
        if (launcher == "this") launcher = runtime + "/x";
        if (!launcher.isNull()) put(data + "/prefix-records/0.json", "{\"prefix\":\"" + disk.toUtf8() + "\",\"launcher\":\"" + launcher.toUtf8() + "\"}");
        QCOMPARE(int(first().hold), expected);
    }
    void aRecordedPrefixThatCannotBeFoundStillHolds_data() {
        QTest::addColumn<bool>("renamed");
        QTest::newRow("renamed-prefix") << true;
        QTest::newRow("dangling-prefixes-link") << false;
    }
    void aRecordedPrefixThatCannotBeFoundStillHolds() {
        QFETCH(bool, renamed);
        const QString record = data + "/prefix-records/0.json";
        put(record, "{\"prefix\":\"" + prefix.toUtf8() + "\",\"launcher\":\"" + runtime.toUtf8() + "/x\"}");
        if (renamed) {
            QVERIFY(QDir().rename(prefix, prefix + "-moved"));
        } else {
            // The prefixes folder on a disk that is away.
            QVERIFY(QDir().rename(data + "/prefixes", outside->path() + "/disk"));
            QVERIFY(QFile::link(outside->path() + "/away", data + "/prefixes"));
        }
        refused("recorded for");
        QVERIFY2(error.contains("delete " + record), qPrintable(error));
        QVERIFY(QFileInfo::exists(record));
    }
    void unreadableProcessesThatCouldBeDarlingCountAsUnknown_data() {
        QTest::addColumn<QByteArray>("comm"); QTest::addColumn<bool>("unknown");
        QTest::newRow("darlingserver") << QByteArray("darlingserver") << true;
        QTest::newRow("no name") << QByteArray() << true;
        QTest::newRow("sshd") << QByteArray("sshd") << false;
    }
    void unreadableProcessesThatCouldBeDarlingCountAsUnknown() {
        QFETCH(QByteArray, comm); QFETCH(bool, unknown);
        process({}, comm);
        QVERIFY(first().running == (unknown ? Running::Unknown : Running::No));
    }
    void publishChecksTheLimitAgain() {
        install(runtimes + "/" + kB, kB);
        QVERIFY(limitError(data, proc->path()).isEmpty());
        const QString staging = runtimes + "/nightly-20260104-dddddddddd.partial", id = "nightly-20260104-dddddddddd";
        install(staging, id); install(runtimes + "/" + kC, kC);
        const QString full = publish(data, staging, id, proc->path());
        QVERIFY2(full.contains("limit 3") && full.contains(kC) && QFileInfo::exists(staging), qPrintable(full));
        QVERIFY(QDir(runtimes + "/" + kC).removeRecursively());
        QCOMPARE(publish(data, staging, id, proc->path()), QString());
        QVERIFY(!QFileInfo::exists(staging) && QFileInfo::exists(runtimes + "/" + id + "/nightly-receipt.json"));
    }
    void removesOnlyTheRuntimeFolderAndFollowsNoLink() {
        put(runtime + ".json"); put(outside->path() + "/keep");
        QVERIFY(QFile::link(outside->path(), runtime + "/opt/link"));
        QVERIFY(::chmod((runtime + "/opt/darling/bin").toUtf8().constData(), 0500) == 0);
        QVERIFY(!removeA({}, false) && error.contains("--yes") && QFileInfo::exists(runtime));
        QVERIFY2(removeA(), qPrintable(error));
        QCOMPARE(QDir(runtimes).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name), QStringList({".archive.lock", kA + ".json"}));
        QVERIFY(QFileInfo::exists(prefix + "/Users/me/doc") && QFileInfo::exists(outside->path() + "/keep"));
    }
    void refusesBadIdsLinksAndForeignReceipts() {
        for (const QString &id : {QString("../runtimes/") + kA, QString("v2026.01.01-abcdef0"), kA + "\n", kA + "/opt"})
            QVERIFY(!NightlyStore::remove(data, id, true, &report, &error) && error.startsWith("Not a nightly id"));
        put(runtime + "/nightly-receipt.json", receipt(kB));
        refused("receipt");
        QVERIFY(QDir().rename(runtime, outside->path() + "/moved") && QFile::link(outside->path() + "/moved", runtime));
        QVERIFY(!removeA() && error.contains("not a plain folder") && QFileInfo::exists(outside->path() + "/moved/opt"));
    }
    void refusesAStartBetweenTheChecksAndTheRename_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"old path", "new path", "record", "selection"}) QTest::newRow(how) << QString(how);
    }
    void refusesAStartBetweenTheChecksAndTheRename() {
        QFETCH(QString, how);
        const Hooks hooks{[&](const QString &trash) {
            const QString launcher = "/opt/darling/bin/darling";
            if (how == "record") put(data + "/prefix-records/0.json", "{\"prefix\":\"" + prefix.toUtf8() + "\",\"launcher\":\"" + (runtime + launcher).toUtf8() + "\"}");
            else if (how == "selection") QSettings("cristim", "darling-launcher").setValue("darling", runtime + launcher);
            else process((how == "old path" ? runtime : trash) + launcher, "x");
        }};
        refused(how == "record" ? "recorded for" : how == "selection" ? "selected" : "running", hooks);
    }
    void anUndoneRemovalIsBackBeforeTheMarkerGoes() {
        bool seen = false;
        const Hooks hooks{[&](const QString &trash) { process(trash + "/opt/darling/bin/darling", "x"); }, [&] {
            seen = QFileInfo::exists(runtime + "/.launcher-removing") && installed(data, proc->path()).size() == 1 && sweep(data, proc->path()).isEmpty();
        }};
        refused("running", hooks);
        QVERIFY(seen);
    }
    void aMarkerLeftInARestoredRuntimeIsHarmless() {
        put(runtime + "/.launcher-removing", kA.toLatin1());
        QCOMPARE(sweep(data, proc->path()), QString());
        QCOMPARE(first().id, kA);
        QVERIFY2(removeA(), qPrintable(error));
        QVERIFY(!QFileInfo::exists(runtime));
    }
    void namesTheRecordToClear() {
        put(data + "/prefix-records/0.json", "{\"prefix\":\"/mnt/disk\"}");
        refused("delete that file");
        QVERIFY2(error.contains("/mnt/disk") && error.contains("0.json"), qPrintable(error));
    }
    void refusesMountsAndALockedStore() {
        put(proc->path() + "/self/mountinfo", "1 2 0:1 / " + runtime.toUtf8() + "/opt rw - x x rw\n");
        refused("mounted");
        QVERIFY(QFile::remove(proc->path() + "/self/mountinfo"));
        refused("mount table");
        QString why; SafeFs::Fd lock(SafeFs::lockFile(data, "runtimes/.archive.lock", 0700, &why));
        QVERIFY(lock.fd >= 0);
        refused("holds");
    }
    void sweepFinishesOnlyMarkedUnusedRemovals() {
        const QString done = trashFor(kB, kB.toLatin1()), bare = trashFor(kC, {}), wrong = trashFor("nightly-20260104-dddddddddd", kB.toLatin1());
        put(runtimes + "/.trash-other/f");
        const QString empty = runtimes + "/.trash-" + kC + "-2e";
        QVERIFY(QDir().mkpath(empty));
        const QString left = sweep(data, proc->path());
        QVERIFY2(left.contains(bare) && left.contains(wrong) && !left.contains(done), qPrintable(left));
        QVERIFY(!QFileInfo::exists(done) && QFileInfo::exists(bare + "/opt/f") && QFileInfo::exists(wrong + "/opt/f"));
        QVERIFY(QFileInfo::exists(runtime) && QFileInfo::exists(runtimes + "/.trash-other/f"));
        QVERIFY(!QFileInfo::exists(empty) && !left.contains(empty));
    }
    void sweepSparesARunningTree() {
        const QString trash = trashFor(kB, kB.toLatin1());
        process(trash + "/opt/f", "x");
        QVERIFY(sweep(data, proc->path()).contains("running") && QFileInfo::exists(trash + "/opt/f"));
    }
    void theRealBinaryRemoves() {
        QVERIFY(launcher(2, {"nightly", "remove"}).startsWith("usage:"));
        QSettings("cristim", "darling-launcher").setValue("runtimeRoot", runtime);
        QVERIFY(launcher(3, {"nightly", "remove", kA, "--yes", "--json"}).contains("\"code\":\"refused\""));
        QSettings("cristim", "darling-launcher").clear();
        QVERIFY(launcher(3, {"nightly", "remove", kA}).contains("Confirm with --yes") || launcher(3, {"nightly", "remove", kA}).contains("Cannot tell"));
        const QByteArray text = launcher(0, {"nightly", "remove", kA, "--yes"});
        if (text.contains("Cannot tell whether a process")) QSKIP("a Darling process of another user is running on this host");
        QVERIFY2(text.startsWith("Deleted ") && !QFileInfo::exists(runtime), text);
    }
    void theRealBinaryListsInstalledNightlies() {
        const QByteArray text = launcher(0, {"nightly", "installed"});
        QVERIFY2(text.startsWith((kA + "\t2026-01-01\taaaaaaaaaa\t").toUtf8()), text);
        QVERIFY(launcher(0, {"--headless", "nightly", "installed", "--json"}).contains("\"nightlies\":[{"));
        QVERIFY(launcher(2, {"nightly", "installed", "--bogus"}).startsWith("usage:"));
    }
};
QTEST_GUILESS_MAIN(NightlyStoreTest)
#include "nightlystore_test.moc"
