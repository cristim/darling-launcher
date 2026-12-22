// SPDX-License-Identifier: GPL-3.0-or-later
#include "discovery.h"
#include "nightlystore.h"
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>
#include <memory>

using namespace NightlyStore;
static const QString kA = "nightly-20260101-aaaaaaaaaa", kB = "nightly-20260102-bbbbbbbbbb", kC = "nightly-20260103-cccccccccc";
static void put(const QString &path, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
}
static QByteArray receipt(const QString &id) { return "{\"date\":\"" + id.section('-', 1, 1).toUtf8() + "\",\"commit\":\"" + id.section('-', 2).toUtf8() + "\"}"; }
static void install(const QString &dir, const QString &id) { put(dir + "/nightly-receipt.json", receipt(id)); put(dir + "/opt/darling/bin/darling"); }

class NightlyStoreTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
    std::unique_ptr<QTemporaryDir> proc, outside;
    QString data, runtimes, runtime, prefix;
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
        QVERIFY(first().hold == Hold::None && first().running == Running::No && first().bytes > 0);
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
    void theRealBinaryListsInstalledNightlies() {
        const QByteArray text = launcher(0, {"nightly", "installed"});
        QVERIFY2(text.startsWith((kA + "\t2026-01-01\taaaaaaaaaa\t").toUtf8()), text);
        QVERIFY(launcher(0, {"--headless", "nightly", "installed", "--json"}).contains("\"nightlies\":[{"));
        QVERIFY(launcher(2, {"nightly", "installed", "--bogus"}).startsWith("usage:"));
    }
};
QTEST_GUILESS_MAIN(NightlyStoreTest)
#include "nightlystore_test.moc"
