// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "discovery.h"
#include "launchenv.h"
#include "nightly_fixture.h"
#include "nightlystore.h"
#include "prefixgate.h"
#include "safefs.h"
#include <QTemporaryDir>
#include <QtTest>
#include <sys/stat.h>

class NightlyRuntimeTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
    static QProcessEnvironment dirty() {
        QProcessEnvironment env;
        env.insert("DARLING_ROOTLESS", "1"); env.insert("DARLING_NONROOT", "1"); env.insert("DARLING_INSTALL_PREFIX", "/stale"); env.insert("PATH", "/usr/bin:/bin");
        return env;
    }
private slots:
    void init() {
        const QString dir = home.path() + "/" + QTest::currentTestFunction() + (QTest::currentDataTag() ? QTest::currentDataTag() : "");
        QVERIFY(QDir().mkpath(dir)); qputenv("HOME", dir.toUtf8()); qputenv("XDG_CONFIG_HOME", (dir + "/config").toUtf8());
    }
    void discoveredBesideOtherRuntimesAndOnlyWhenComplete() {
        const QString launcher = makeNightly(fakeDarling("exit 0"));
        const auto found = LauncherDiscovery::runtimes({}, {});
        QCOMPARE(found.size(), 1); QCOMPARE(found.first().launcher, launcher);
        QCOMPARE(found.first().installRoot, QDir::homePath() + "/.darling-launcher/runtimes/" + kNightlyId + "/opt/darling");
        QCOMPARE(NightlyRuntime::id(launcher), QString(kNightlyId));
        QCOMPARE(NightlyRuntime::id("/usr/local/bin/darling"), QString());
        QVERIFY(QFile::remove(found.first().installRoot + "/bin/darlingserver"));
        QVERIFY(LauncherDiscovery::runtimes({}, {}).isEmpty());
    }
    void rootlessForANightlyAndOnlyThen() {
        const QString launcher = makeNightly(fakeDarling("exit 0"));
        QProcessEnvironment env = dirty(); QString error;
        QVERIFY2(LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &env, launcher, "/another/runtime", "/p", &error), qPrintable(error));
        QCOMPARE(env.value("DARLING_ROOTLESS"), QString("1")); QVERIFY(!env.contains("DARLING_NONROOT")); QCOMPARE(env.value("DPREFIX"), QString("/p"));
        QCOMPARE(env.value("DARLING_INSTALL_PREFIX"), QFileInfo(QFileInfo(launcher).absolutePath()).absolutePath());
        env = dirty();
        QVERIFY(LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &env, "/usr/local/bin/darling", "/image", "/p", &error));
        // Another runtime keeps the user's switches.
        QCOMPARE(env.value("DARLING_ROOTLESS"), QString("1")); QCOMPARE(env.value("DARLING_NONROOT"), QString("1")); QCOMPARE(env.value("DARLING_INSTALL_PREFIX"), QString("/image"));
    }
    void deletedOrDamagedNightlyIsRefused_data() {
        QTest::addColumn<QString>("damage"); QTest::addColumn<QString>("expected");
        QTest::newRow("deleted") << "all" << "is not installed";
        QTest::newRow("no-server") << "server" << "incomplete or damaged";
        QTest::newRow("no-image") << "image" << "incomplete or damaged";
        QTest::newRow("setuid") << "setuid" << "setuid";
        QTest::newRow("launcher-link") << "link" << "missing or is a link";
    }
    void deletedOrDamagedNightlyIsRefused() {
        QFETCH(QString, damage); QFETCH(QString, expected);
        const QString launcher = makeNightly(fakeDarling("exit 0"));
        const QString root = QFileInfo(QFileInfo(launcher).absolutePath()).absolutePath();
        if (damage == "all") QVERIFY(QDir(QFileInfo(QFileInfo(root).absolutePath()).absolutePath()).removeRecursively());
        if (damage == "server") QVERIFY(QFile::remove(root + "/bin/darlingserver"));
        if (damage == "image") QVERIFY(QDir(root + "/libexec").removeRecursively());
        if (damage == "setuid") QVERIFY(::chmod(QFile::encodeName(launcher).constData(), 04700) == 0);
        if (damage == "link") { QVERIFY(QFile::remove(launcher)); QVERIFY(QFile::link("/bin/true", launcher)); }
        QProcessEnvironment env = dirty(); const QProcessEnvironment before = env; QString error;
        QVERIFY(!LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &env, launcher, {}, "/p", &error));
        QVERIFY2(error.contains(expected), qPrintable(error)); QVERIFY(env == before);
    }
    void maintenanceRunsAreRootless() {
        const QString launcher = makeNightly(fakeDarling("exit 0")), prefix = QDir::homePath() + "/p";
        QVERIFY(QDir().mkpath(prefix));
        qputenv("DARLING_NONROOT", "1");
        LauncherCore::repairPrefix(launcher, {}, prefix);
        qunsetenv("DARLING_NONROOT");
        QFile calls(prefix + ".calls"); QVERIFY(calls.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = calls.readAll().trimmed().split('\n');
        QVERIFY(lines.size() > 3); QVERIFY(lines.first().startsWith("shutdown "));
        for (const auto &line : lines) QVERIFY2(line.endsWith(" rootless=1 nonroot=unset"), line.constData());
    }
    void aPrefixOfAnotherRuntimeNeedsAnUpdate() {
        const QString a = makeNightly(fakeDarling("exit 0")), b = makeNightly(fakeDarling("exit 0"), "nightly-20261222-abcdefabcd");
        const QString prefix = NightlyRuntime::sharedPrefix(), other = "/usr/bin/darling";
        QVERIFY(QDir().mkpath(prefix));
        auto state = [&](const QString &launcher) { const auto u = NightlyRuntime::prefixUpdate(launcher, prefix); return u.needed() ? u.from + " > " + u.to : QString(); };
        QString error;
        QCOMPARE(state(a), QString()); // never set up: nothing to update
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        QCOMPARE(state(a), "unknown > " + QString(kNightlyId));
        QCOMPARE(state(other), QString()); // existing prefixes of other runtimes keep working
        QVERIFY2(NightlyRuntime::recordRuntime(a, prefix, &error), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/.darling-launcher")); // the record is not the guest's to change
        QCOMPARE(state(a), QString());
        QCOMPARE(state(b), QString(kNightlyId) + " > nightly-20261222-abcdefabcd");
        QCOMPARE(state(other), QString(kNightlyId) + " > " + other);
        QProcessEnvironment env = dirty(); const QProcessEnvironment before = env; NightlyRuntime::PrefixUpdate update;
        QVERIFY(!LaunchEnv::useRuntime(LaunchEnv::Purpose::Start, &env, b, {}, prefix, &error, &update));
        QVERIFY(update.needed()); QVERIFY(env == before); QVERIFY(error.startsWith("Prefix needs update"));
        QVERIFY(LaunchEnv::useRuntime(LaunchEnv::Purpose::Stop, &env, b, {}, prefix, &error));
        // Neither maintenance path starts it, and repair does not even stop it.
        QVERIFY(!LauncherCore::checkPrefix(b, {}, prefix).first().ok);
        QCOMPARE(LauncherCore::repairPrefix(b, {}, prefix).first().name, QString("Prefix needs update"));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
        QDir records(QDir::homePath() + "/.darling-launcher/prefix-records");
        QVERIFY(writeFile(records.filePath(records.entryList(QDir::Files).first()), "not json"));
        QCOMPARE(state(a), "unknown > " + QString(kNightlyId));
        QCOMPARE(state(other), "unknown > " + other);
    }
    void theStoreKeepsARecordedNightlyAndNoneStartsDuringARemoval() {
        const QString launcher = makeNightly(fakeDarling("exit 0")), data = LauncherDiscovery::dataRoot(), prefix = NightlyRuntime::sharedPrefix();
        QString error, report;
        {
            const SafeFs::Fd removal(SafeFs::lockFile(data, "runtimes/.archive.lock", 0700, &error));
            QVERIFY(removal.fd >= 0);
            QVERIFY(!NightlyRuntime::recordRuntime(launcher, prefix, &error));
            QVERIFY2(error.contains("being removed"), qPrintable(error));
            QVERIFY(!QFileInfo::exists(data + "/prefix-records"));
        }
        QVERIFY2(NightlyRuntime::recordRuntime(launcher, prefix, &error), qPrintable(error));
        QVERIFY(!NightlyStore::remove(data, kNightlyId, true, &report, &error));
        QVERIFY2(error.contains("recorded for the prefix"), qPrintable(error));
        // Built runtimes go on sharing a prefix.
        QVERIFY(NightlyRuntime::recordRuntime("/a/darling", data + "/p", &error));
        QVERIFY(QDir().mkpath(data + "/p/private/etc"));
        QVERIFY(!NightlyRuntime::prefixUpdate("/b/darling", data + "/p").needed());
    }
    void anOlderLauncherIsNeverRun() {
        const QString launcher = makeNightly("#!/bin/sh\n: > \"$DPREFIX/ran\"\n"), prefix = QDir::homePath() + "/p";
        QVERIFY(QDir().mkpath(prefix));
        QProcessEnvironment env = dirty(); env.insert("DPREFIX", prefix); QString error;
        QVERIFY(NightlyRuntime::preflight(launcher, env).contains("too old"));
        PrefixGate::Start gate;
        QVERIFY(!NightlyRuntime::beforeStart(launcher, prefix, env, gate, &error));
        QVERIFY(!LaunchEnv::useRuntime(LaunchEnv::Purpose::Stop, &env, launcher, {}, prefix, &error));
        QVERIFY2(error.contains("too old"), qPrintable(error));
        LauncherCore::repairPrefix(launcher, {}, prefix);
        QVERIFY(LauncherDiscovery::runtimes({}, {}).isEmpty());
        QVERIFY(!QFileInfo::exists(prefix + "/ran"));
    }
    void aRecordOfAPrefixThatWasNeverInitializedIsIgnored() {
        const QString a = makeNightly(fakeDarling("exit 0")), b = makeNightly(fakeDarling("exit 0"), "nightly-20261222-abcdefabcd");
        const QString prefix = NightlyRuntime::sharedPrefix();
        QString error;
        QVERIFY(NightlyRuntime::recordRuntime(a, prefix, &error));
        QVERIFY(!NightlyRuntime::prefixUpdate(b, prefix).needed()); // deleted
        QVERIFY(QDir().mkpath(prefix));
        QVERIFY(!NightlyRuntime::prefixUpdate(b, prefix).needed()); // empty
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        const QString message = NightlyRuntime::prefixUpdate(b, prefix).message(prefix);
        QVERIFY2(message.contains("Select " + QString(kNightlyId) + " again, or initialize another, empty folder"), qPrintable(message));
    }
    void preflightNamesEveryProblem_data() {
        QTest::addColumn<QByteArray>("status"); QTest::addColumn<QString>("expected");
        QTest::newRow("ok") << QByteArray(kStatusOk) << QString();
        auto with = [](const char *from, const char *to) { return QByteArray(kStatusOk).replace(from, to); };
        QTest::newRow("mode") << with("\"rootless\"", "\"nonroot\"") << "instead of rootless";
        QTest::newRow("userns") << with("\"userns_allowed\":true", "\"userns_allowed\":false") << "user namespaces";
        QTest::newRow("prefix-error") << with("\"error\":null", "\"error\":\"HOME is not set\"") << "HOME is not set";
        QTest::newRow("state") << with("\"state\":\"empty\"", "\"state\":\"uninitialized\"") << "not empty and not an initialized";
        QTest::newRow("image") << with("\"exists\":true", "\"exists\":false") << "image is missing";
        QTest::newRow("other-mode") << with("\"running\":false", "\"running\":true,\"mode\":\"root\"") << "another mode";
        QTest::newRow("garbage") << QByteArray("16K pages are not supported") << "16K pages are not supported";
    }
    void preflightNamesEveryProblem() {
        QFETCH(QByteArray, status); QFETCH(QString, expected);
        const QString launcher = makeNightly(fakeDarling("exit 0", status));
        QProcessEnvironment env = dirty(); env.insert("DPREFIX", QDir::homePath() + "/p");
        const QString problem = NightlyRuntime::preflight(launcher, env);
        if (expected.isEmpty()) QCOMPARE(problem, QString()); else QVERIFY2(problem.contains(expected), qPrintable(problem));
    }
};
QTEST_GUILESS_MAIN(NightlyRuntimeTest)
#include "nightlyruntime_test.moc"
