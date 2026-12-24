// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "discovery.h"
#include "launchenv.h"
#include "log.h"
#include "nightliescli.h"
#include "nightly_fixture.h"
#include "nightlystore.h"
#include "prefixgate.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>
#include <fcntl.h>
#include <future>
#include <memory>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const QString kNewer = "nightly-20261222-abcdefabcd";

class NightlyRuntimeTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
    static QProcessEnvironment dirty() {
        QProcessEnvironment env;
        env.insert("DARLING_ROOTLESS", "1"); env.insert("DARLING_NONROOT", "1"); env.insert("DARLING_INSTALL_PREFIX", "/stale"); env.insert("PATH", "/usr/bin:/bin");
        return env;
    }
    // Returns the exit code of `nightly use <args>`, with both streams in *output.
    static int use(const QStringList &args, QString *output) {
        output->clear();
        QTextStream stream(output);
        // The host's own processes stay out of the running check.
        const PrefixState::ProcFs real = PrefixState::systemProcFs();
        const auto restore = qScopeGuard([&] { PrefixState::systemProcFs() = real; });
        PrefixState::systemProcFs().procRoot = QDir::homePath() + "/proc";
        QDir().mkpath(PrefixState::systemProcFs().procRoot);
        return nightliesMainAt({}, QStringList{"use"} + args, stream, stream);
    }
    static QStringList selection() {
        QSettings settings("cristim", "darling-launcher");
        settings.sync();
        return {settings.value("prefix").toString(), settings.value("darling").toString(), settings.value("runtimeRoot").toString()};
    }
    static QByteArray contents(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    // A clean store with two nightlies and a prefix, not made yet, recorded for the older one: its launcher and path.
    static std::pair<QString, QString> pinnable() {
        const QString data = LauncherDiscovery::dataRoot(), prefix = QDir::homePath() + "/pinned";
        for (const QString &dir : {data + "/runtimes", data + "/prefix-records", prefix}) QDir(dir).removeRecursively();
        QSettings("cristim", "darling-launcher").clear();
        writeFile(QDir::homePath() + "/proc/self/mountinfo", "");
        QDir().mkpath(QDir::homePath() + "/proc/1");
        const QString old = makeNightly(fakeDarling("exit 0"));
        makeNightly(fakeDarling("exit 0"), kNewer);
        QString error;
        if (!NightlyRuntime::recordRuntime(old, prefix, &error)) qWarning("%s", qPrintable(error));
        return {old, prefix};
    }
private slots:
    void useSelectsANightlyAndInitializesItsPrefix_data() {
        QTest::addColumn<bool>("named");
        QTest::newRow("shared") << false;
        QTest::newRow("new-folder") << true;
    }
    void useSelectsANightlyAndInitializesItsPrefix() {
        QFETCH(bool, named);
        QSettings("cristim", "darling-launcher").clear();
        const QString launcher = makeNightly(fakeDarling("exit 0"));
        const QString prefix = named ? QDir::homePath() + "/new" : NightlyRuntime::sharedPrefix();
        QStringList args{kNightlyId, "--json"};
        if (named) args << "--prefix" << prefix + "/";
        QString output;
        QVERIFY2(use(args, &output) == 0, qPrintable(output));
        QVERIFY2(output.contains("\"ok\":true") && output.contains("DPREFIX='" + prefix + "' DARLING_ROOTLESS=1 '" + launcher + "' shutdown"), qPrintable(output));
        QCOMPARE(selection(), QStringList({prefix, launcher, QFileInfo(QFileInfo(launcher).absolutePath()).absolutePath()}));
        QVERIFY(QSettings("cristim", "darling-launcher").value("darlingAdopted").toBool());
        QCOMPARE(contents(prefix + ".calls"), QByteArray("status rootless=1 nonroot=unset\nshell rootless=1 nonroot=unset\n"));
        QVERIFY(NightlyRuntime::record(prefix).value("never_setuid").toBool()); // recorded before the first start
    }
    void useRefusesAndKeepsTheSelection_data() {
        QTest::addColumn<QString>("how"); QTest::addColumn<QString>("expected");
        QTest::newRow("running") << "running" << "running or starting";
        QTest::newRow("current-running") << "current" << "running or starting";
        QTest::newRow("starting") << "starting" << "running or starting";
        QTest::newRow("unfinished-update") << "journal" << "did not finish";
        QTest::newRow("another-runtime") << "recorded" << "Prefix needs update";
        QTest::newRow("locked") << "locked" << "the launcher is changing this prefix";
        QTest::newRow("relative") << "relative" << "absolute";
        QTest::newRow("in-the-source") << "volume" << "source volume";
        QTest::newRow("in-a-runtime") << "runtime" << "inside the runtimes folder";
        QTest::newRow("link-into-the-runtimes") << "runtime-link" << "inside the runtimes folder";
        QTest::newRow("not-installed") << "missing" << "is not installed";
        QTest::newRow("status-refuses") << "status" << "instead of rootless";
    }
    void useRefusesAndKeepsTheSelection() {
        QFETCH(QString, how); QFETCH(QString, expected);
        const QByteArray status = how == "status" ? QByteArray(kStatusOk).replace("rootless", "setuid") : QByteArray(kStatusOk);
        makeNightly(fakeDarling("exit 0", status));
        const QString home = QDir::homePath(), prefix = home + "/p", other = home + "/other", id = how == "missing" ? "nightly-20261222-abcdefabcd" : kNightlyId;
        QVERIFY(QDir().mkpath(prefix));
        QSettings("cristim", "darling-launcher").clear();
        QSettings("cristim", "darling-launcher").setValue("prefix", other);
        QString why, target = how == "relative" ? QString("p") : prefix, stop;
        const QString launcher = NightlyRuntime::launcherPath(home + "/.darling-launcher/runtimes/" + id);
        if (how == "running") stop = "DPREFIX='" + prefix + "' DARLING_ROOTLESS=1 '" + launcher + "' shutdown";
        if (how == "current") {
            QVERIFY(NightlyRuntime::recordRuntime("/usr/local/bin/darling", other, &why));
            stop = "DPREFIX='" + other + "' '/usr/local/bin/darling' shutdown";
        }
        if (how == "runtime") target = home + "/.darling-launcher/runtimes/nightly-20261222-abcdefabcd/p";
        if (how == "runtime-link") {
            QVERIFY(QFile::link(home + "/.darling-launcher/runtimes", home + "/link"));
            target = home + "/link/new/p";
        }
        SafeFs::Fd lock;
        if (how == "running") QVERIFY(writeFile(prefix + "/.init.pid", "x"));
        if (how == "current") QVERIFY(writeFile(other + "/.init.pid", "x"));
        if (how == "starting")
            QVERIFY(writeFile(home + "/proc/7/comm", "darling\n") && writeFile(home + "/proc/7/environ", "DPREFIX=" + prefix.toUtf8()));
        if (how == "journal") QVERIFY(QDir().mkpath(prefix + "/private/etc") && writeFile(prefix + "/.darling-launcher/updates/1/journal.json", "{\"state\":\"applying\"}")
                                      && NightlyRuntime::recordRuntime(NightlyRuntime::launcherPath(home + "/.darling-launcher/runtimes/" + id), prefix, &why));
        if (how == "recorded") QVERIFY(QDir().mkpath(prefix + "/private/etc") && NightlyRuntime::recordRuntime("/usr/local/bin/darling", prefix, &why));
        if (how == "locked") {
            lock.fd = SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, &why);
            QVERIFY(lock.fd >= 0);
        }
        if (how == "volume") QSettings("cristim", "darling-launcher").setValue("volume", home);
        const QStringList before = selection();
        QString output;
        QCOMPARE(use({id, "--prefix", target}, &output), 3);
        QVERIFY2(output.contains(expected) && output.contains(stop), qPrintable(output));
        if (how.startsWith("runtime")) QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(selection(), before);
        QVERIFY(!contents(prefix + ".calls").contains("shell"));
    }
    void useReportsAFailedInitializationAndKeepsTheSelection() {
        makeNightly(fakeDarling("exit 7"));
        const QStringList before = selection();
        QString output;
        QCOMPARE(use({kNightlyId, "--json"}, &output), 3);
        QVERIFY2(output.contains("\"code\":\"init-failed\"") && output.contains("exit 7"), qPrintable(output));
        QCOMPARE(selection(), before);
    }
    void useLetsOnlyOneRunAtATime() {
        makeNightly(fakeDarling("sleep 1"));
        makeNightly(fakeDarling("exit 0"), "nightly-20261222-abcdefabcd");
        const QString prefix = QDir::homePath() + "/p";
        int second = -1;
        QString output, refusal;
        QTimer::singleShot(200, this, [&] { second = use({"nightly-20261222-abcdefabcd", "--prefix", prefix}, &refusal); });
        QVERIFY2(use({kNightlyId, "--prefix", prefix}, &output) == 0, qPrintable(output));
        QCOMPARE(second, 3);
        QVERIFY2(refusal.contains("Another `nightly use` is running"), qPrintable(refusal));
    }
    void useShutsThePrefixDownOnASignal_data() {
        QTest::addColumn<QByteArray>("signal");
        QTest::newRow("ctrl-c") << QByteArray("INT");
        QTest::newRow("term") << QByteArray("TERM");
    }
    void useShutsThePrefixDownOnASignal() {
        QFETCH(QByteArray, signal);
        // $PPID is this process, which runs `use`.
        makeNightly(fakeDarling("if [ \"$1\" = shell ]; then kill -" + signal + " $PPID; exec sleep 30; fi"));
        const QStringList before = selection();
        const QString prefix = QDir::homePath() + "/p";
        QString output;
        QCOMPARE(use({kNightlyId, "--prefix", prefix}, &output), 3);
        QVERIFY2(output.contains("cancelled"), qPrintable(output));
        QVERIFY(contents(prefix + ".calls").contains("shutdown "));
        QCOMPARE(selection(), before);
    }
    void useReportsAChoiceItCannotSave() {
        makeNightly(fakeDarling("exit 0"));
        QSettings settings("cristim", "darling-launcher");
        settings.clear();
        settings.sync();
        const QString file = settings.fileName();
        QFile::remove(file);
        QVERIFY(QDir().mkpath(file)); // a folder where the settings file goes
        const auto restore = qScopeGuard([&] {
            QDir().rmdir(file);
            QSettings("cristim", "darling-launcher").clear();
        });
        QString output;
        QCOMPARE(use({kNightlyId, "--json"}, &output), 4);
        QVERIFY2(output.contains("\"code\":\"not-saved\""), qPrintable(output));
    }
    void useNeedsOneNightlyId() {
        QString output;
        for (const QStringList &args : {QStringList{}, {"nightly-1"}, {"../x"}, {kNightlyId, "--prefix"}, {kNightlyId, "--yes"}, {""}}) {
            QCOMPARE(use(args, &output), 2);
            QVERIFY2(output.contains("usage: darling-launcher nightly use"), qPrintable(output));
        }
        QVERIFY(!QFileInfo::exists(NightlyRuntime::sharedPrefix()));
    }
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
        const QString file = records.filePath(records.entryList(QDir::Files).first());
        QVERIFY(writeFile(file, "not json"));
        QCOMPARE(state(a), "unknown > " + QString(kNightlyId));
        QVERIFY(NightlyRuntime::prefixUpdate(a, prefix).message(prefix).contains("The record " + file + " is damaged."));
        QVERIFY(::chmod(QFile::encodeName(file).constData(), 0) == 0);
        const QString unreadable = "Cannot read the record " + file + ". Make it readable";
        QVERIFY(NightlyRuntime::prefixUpdate(a, prefix).message(prefix).contains(unreadable));
        QVERIFY(!NightlyRuntime::recordRuntime("/a/darling", prefix, &error));
        QVERIFY2(error.startsWith(unreadable), qPrintable(error));
        QVERIFY(::chmod(QFile::encodeName(file).constData(), 0600) == 0);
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
    void aPinHoldsItsNightlyUntilItIsCleared_data() {
        QTest::addColumn<int>("pin");
        QTest::addColumn<QString>("why");
        QTest::newRow("update_to") << int(NightlyRuntime::Pin::UpdateTo) << "for an update of the prefix %1 that did not finish";
        QTest::newRow("rollback_runtime") << int(NightlyRuntime::Pin::Rollback) << "kept for a rollback of the prefix %1";
    }
    void aPinHoldsItsNightlyUntilItIsCleared() {
        QFETCH(int, pin);
        QFETCH(QString, why);
        const auto [old, prefix] = pinnable();
        const QString data = LauncherDiscovery::dataRoot(), proc = QDir::homePath() + "/proc";
        QString error, report;
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin(pin), kNewer, &error), qPrintable(error));
        QVERIFY(!NightlyStore::remove(data, kNewer, true, &report, &error, proc));
        QVERIFY2(error.contains(why.arg(prefix)), qPrintable(error));
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin(pin), {}, &error), qPrintable(error));
        QCOMPARE(NightlyRuntime::recordedLauncher(prefix), old);
        QVERIFY2(NightlyStore::remove(data, kNewer, true, &report, &error, proc), qPrintable(error));
    }
    void noRemovalSlipsBetweenTheCheckAndThePin() {
        const QString prefix = pinnable().second, data = LauncherDiscovery::dataRoot(), proc = QDir::homePath() + "/proc";
        QString error, report, refused;
        const auto tidy = qScopeGuard([] { NightlyRuntime::recordReadHook() = nullptr; });
        // A removal that starts while the pin is being written.
        NightlyRuntime::recordReadHook() = [&] { QVERIFY(!NightlyStore::remove(data, kNewer, true, &report, &refused, proc)); };
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error), qPrintable(error));
        NightlyRuntime::recordReadHook() = nullptr;
        QVERIFY2(refused.contains("runtimes/.archive.lock"), qPrintable(refused));
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, {}, &error), qPrintable(error));
        // A pin that starts while the removal is under way.
        NightlyStore::Hooks hooks;
        hooks.afterRename = [&](const QString &) { QVERIFY(!NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error)); };
        QVERIFY2(NightlyStore::remove(data, kNewer, true, &report, &refused, proc, hooks), qPrintable(refused));
        QVERIFY2(error.contains("being removed"), qPrintable(error));
        QVERIFY(!NightlyRuntime::record(prefix).contains("update_to"));
    }
    void aPinIsRefusedWithoutItsNightlyOrItsRecord() {
        const QString prefix = pinnable().second;
        QString error;
        const auto refused = [&](const QString &of, const QString &nightly) {
            return !NightlyRuntime::setPin(of, NightlyRuntime::Pin::Rollback, nightly, &error) ? error : QString("set");
        };
        QVERIFY2(refused(prefix, "nightly-20261223-fedcbafedc").contains("is not installed"), qPrintable(error));
        QVERIFY2(refused(prefix, "../elsewhere").contains("Not a nightly id"), qPrintable(error));
        QVERIFY2(refused(prefix + "-other", kNewer).contains("There is no record"), qPrintable(error));
        QVERIFY(!NightlyRuntime::record(prefix).contains("rollback_runtime"));
        const QDir records(LauncherDiscovery::dataRoot() + "/prefix-records");
        const QString file = records.filePath(records.entryList(QDir::Files).value(0));
        QVERIFY(writeFile(file, "{"));
        QVERIFY2(refused(prefix, kNewer).contains("is damaged"), qPrintable(error));
        QCOMPARE(contents(file), QByteArray("{"));
    }
    // .archive.lock comes first and is not waited for, so a removal never leaves a pin waiting with the records lock.
    void aPinDoesNotWaitForTheRecordsDuringARemoval() {
        const QString prefix = pinnable().second, data = LauncherDiscovery::dataRoot();
        QString error;
        const SafeFs::Fd removal(SafeFs::lockFile(data, "runtimes/.archive.lock", 0700, &error));
        auto records = std::make_unique<SafeFs::Fd>(SafeFs::lockFile(data, "prefix-records/.lock", 0700, &error));
        QVERIFY(removal.fd >= 0 && records->fd >= 0);
        auto pin = std::async(std::launch::async, [&] { return NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error); });
        const bool prompt = pin.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
        records.reset();
        QVERIFY(!pin.get());
        QVERIFY(prompt);
    }
    void aPinIsWrittenToEveryRecordAndOnlyWhenTheyAgree() {
        const auto [old, prefix] = pinnable();
        const QString data = LauncherDiscovery::dataRoot(), tools = QDir::homePath() + "/tools-data";
        const QDir records(data + "/prefix-records");
        const QString name = records.entryList(QDir::Files).value(0), ours = records.filePath(name), theirs = tools + "/prefix-records/" + name;
        const auto tidy = qScopeGuard([] { qunsetenv("DARLING_LAUNCHER_DATA_DIR"); });
        qputenv("DARLING_LAUNCHER_DATA_DIR", QFile::encodeName(tools));
        const auto field = [](const QString &file, const char *key) { return QJsonDocument::fromJson(contents(file)).object().value(key).toString(); };
        const QByteArray other = R"({"launcher":"/a/darling","later_field":"kept"})";
        QString error;
        QVERIFY(writeFile(theirs, other));
        QVERIFY(!NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error));
        for (const QString &part : {ours, theirs, old, QString("/a/darling"), QString("Delete the one that is wrong")})
            QVERIFY2(error.contains(part), qPrintable(error));
        QCOMPARE(contents(theirs), other);
        QVERIFY(!NightlyRuntime::record(prefix).contains("update_to"));
        QJsonObject agreeing = QJsonDocument::fromJson(other).object();
        agreeing.insert("launcher", old);
        QVERIFY(writeFile(theirs, QJsonDocument(agreeing).toJson()));
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error), qPrintable(error));
        QCOMPARE(field(ours, "update_to"), kNewer);
        QCOMPARE(field(theirs, "update_to"), kNewer);
        QCOMPARE(field(theirs, "later_field"), QString("kept"));
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, {}, &error), qPrintable(error));
        QCOMPARE(field(ours, "update_to") + field(theirs, "update_to"), QString());
    }
    void aStartDropsOnlyThePinsNothingNeeds_data() {
        QTest::addColumn<QString>("folder");
        QTest::addColumn<QByteArray>("journal");
        QTest::addColumn<bool>("updateTo");
        QTest::addColumn<bool>("rollback");
        QTest::newRow("no journal") << "used" << QByteArray() << false << true;
        QTest::newRow("open journal") << "used" << QByteArray(R"({"state":"applying"})") << true << true;
        QTest::newRow("unreadable journal") << "used" << QByteArray("{") << true << true;
        QTest::newRow("finished journal") << "used" << QByteArray(R"({"state":"committed"})") << false << true;
        QTest::newRow("empty folder") << "empty" << QByteArray() << false << false;
        QTest::newRow("absent folder") << "absent" << QByteArray() << false << false;
    }
    void aStartDropsOnlyThePinsNothingNeeds() {
        QFETCH(QString, folder);
        QFETCH(QByteArray, journal);
        QFETCH(bool, updateTo);
        QFETCH(bool, rollback);
        const auto [old, prefix] = pinnable();
        QString error;
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::UpdateTo, kNewer, &error), qPrintable(error));
        QVERIFY2(NightlyRuntime::setPin(prefix, NightlyRuntime::Pin::Rollback, kNewer, &error), qPrintable(error));
        if (folder != "absent") QVERIFY(QDir().mkpath(prefix));
        if (folder == "used") QVERIFY(writeFile(prefix + "/doc", "x"));
        if (!journal.isEmpty()) QVERIFY(writeFile(prefix + "/.darling-launcher/updates/1/journal.json", journal));
        QVERIFY2(NightlyRuntime::recordRuntime(old, prefix, &error), qPrintable(error));
        QCOMPARE(NightlyRuntime::record(prefix).contains("update_to"), updateTo);
        QCOMPARE(NightlyRuntime::record(prefix).contains("rollback_runtime"), rollback);
    }
    void theRecordKeepsWhatItHeldAndNamesTheRuntimeManifest() {
        const QString launcher = makeNightly(fakeDarling("exit 0")), data = LauncherDiscovery::dataRoot(), prefix = QDir::homePath() + "/p";
        const QString receipt = data + "/runtimes/" + kNightlyId + "/nightly-receipt.json";
        const auto record = [&] {
            const QDir records(data + "/prefix-records");
            return QJsonDocument::fromJson(contents(records.filePath(records.entryList(QDir::Files).value(0)))).object();
        };
        QString error;
        QVERIFY(writeFile(receipt, "{\"manifest_sha256\":\"abc\"}"));
        QVERIFY2(NightlyRuntime::recordRuntime(launcher, prefix, &error), qPrintable(error));
        QCOMPARE(record().value("runtime_manifest").toString(), QString("abc"));
        // what a later prefix scan adds
        QJsonObject more = record();
        more.insert("manifest", "k.manifest");
        const QString file = data + "/prefix-records/" + QDir(data + "/prefix-records").entryList(QDir::Files).value(0);
        QVERIFY(writeFile(file, QJsonDocument(more).toJson()));
        QVERIFY(NightlyRuntime::recordRuntime(launcher, prefix, &error));
        QCOMPARE(record(), more);
        // Another runtime has no manifest, so the nightly's must not stay with it; the prefix's own does.
        QVERIFY(NightlyRuntime::recordRuntime("/usr/local/bin/darling", prefix, &error));
        QVERIFY(!record().contains("runtime_manifest"));
        QCOMPARE(record().value("manifest").toString(), QString("k.manifest"));
        // A built runtime that did not change keeps the one written for it.
        more = record();
        more.insert("runtime_manifest", "built");
        QVERIFY(writeFile(file, QJsonDocument(more).toJson()));
        QVERIFY(NightlyRuntime::recordRuntime("/usr/local/bin/darling", prefix, &error));
        QCOMPARE(record(), more);
        QVERIFY(writeFile(receipt, "not json"));
        QVERIFY(!NightlyRuntime::recordRuntime(launcher, prefix, &error));
        QVERIFY2(error.contains("receipt"), qPrintable(error));
        QCOMPARE(record(), more);
    }
    void noStartSlipsBetweenTheReadAndTheWriteOfAnother_data() {
        QTest::addColumn<bool>("nightlyFirst");
        QTest::addColumn<bool>("toolsFolder");
        QTest::newRow("nightly first") << true << false;
        QTest::newRow("setuid first") << false << false;
        QTest::newRow("the tools have their own folder") << true << true;
    }
    void noStartSlipsBetweenTheReadAndTheWriteOfAnother() {
        QFETCH(bool, nightlyFirst);
        QFETCH(bool, toolsFolder);
        const QString rootless = makeNightly(fakeDarling("exit 0")), setuid = "/usr/local/bin/darling";
        const QString prefix = QDir::homePath() + "/race", records = LauncherDiscovery::dataRoot() + "/prefix-records";
        const QString first = nightlyFirst ? rootless : setuid, second = nightlyFirst ? setuid : rootless;
        QDir(records).removeRecursively();
        QDir(prefix).removeRecursively();
        const auto tidy = qScopeGuard([] {
            qunsetenv("DARLING_LAUNCHER_DATA_DIR");
            NightlyRuntime::recordReadHook() = nullptr;
        });
        if (toolsFolder) qputenv("DARLING_LAUNCHER_DATA_DIR", QFile::encodeName(QDir::homePath() + "/tools-data"));
        // Probes the file tests/darling_run/test_manifest.py probes.
        const auto locked = [&] {
            const SafeFs::Fd probe(::open(QFile::encodeName(records + "/.lock").constData(), O_RDONLY | O_CLOEXEC));
            return probe.fd >= 0 && ::flock(probe.fd, LOCK_SH | LOCK_NB) != 0;
        };
        QString error;
        bool waiting = true;
        int held = 0, read = 0;
        NightlyRuntime::recordReadHook() = [&] {
            ++read;
            if (locked()) ++held;
            // It can start now, so it does.
            else if (waiting && !toolsFolder) {
                waiting = false;
                NightlyRuntime::recordRuntime(second, prefix, &error);
            }
        };
        QVERIFY2(NightlyRuntime::recordRuntime(first, prefix, &error), qPrintable(error));
        QVERIFY(read > 0);
        QCOMPARE(held, read);
        QVERIFY(!locked());
        NightlyRuntime::recordReadHook() = nullptr;
        if (waiting) QVERIFY2(NightlyRuntime::recordRuntime(second, prefix, &error), qPrintable(error));
        QCOMPARE(NightlyRuntime::record(prefix).value("never_setuid"), QJsonValue(false));
    }
    // The cases tests/darling_run/test_manifest.py runs too. "custom" is the data folder of the Python tools.
    void theRecordSaysWhetherAPrefixNeverRanSetuid_data() {
        QTest::addColumn<QJsonObject>("how");
        QFile file(QStringLiteral(TEST_SOURCE_DIR) + "/tests/never_setuid_cases.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonArray cases = QJsonDocument::fromJson(file.readAll()).array();
        QVERIFY(!cases.isEmpty());
        for (const QJsonValue &one : cases) QTest::newRow(qPrintable(one["name"].toString())) << one.toObject();
    }
    void theRecordSaysWhetherAPrefixNeverRanSetuid() {
        QFETCH(QJsonObject, how);
        const QMap<QString, QString> runtimes{{"nightly", makeNightly(fakeDarling("exit 0"))},
                                              {"newer", makeNightly(fakeDarling("exit 0"), "nightly-20261222-abcdefabcd")},
                                              {"other", "/usr/local/bin/darling"}};
        const QString prefix = QDir::homePath() + "/never-setuid", custom = QDir::homePath() + "/custom-data";
        const QMap<QString, QString> folders{{"home", LauncherDiscovery::dataRoot() + "/prefix-records"}, {"custom", custom + "/prefix-records"}};
        const QString key = QCryptographicHash::hash(prefix.toUtf8(), QCryptographicHash::Sha256).toHex() + ".json";
        const auto mode = [](const QString &path, mode_t value) { ::chmod(QFile::encodeName(path).constData(), value); };
        const auto clear = [&] {
            mode(prefix, 0700);
            mode(prefix + "/private", 0700);
            if (QFileInfo(prefix).isSymLink()) QFile::remove(prefix);
            QDir(prefix).removeRecursively();
        };
        const auto tidy = qScopeGuard([&] {
            qunsetenv("DARLING_LAUNCHER_DATA_DIR");
            clear();
            for (const QString &folder : folders) {
                mode(folder, 0700);
                mode(folder + '/' + key, 0600);
            }
        });
        for (const QString &folder : folders) QDir(folder).removeRecursively();
        qputenv("DARLING_LAUNCHER_DATA_DIR", custom.toUtf8());
        const QJsonObject seed = how["seed"].toObject();
        for (auto it = seed.begin(); it != seed.end(); ++it) {
            const QString path = folders.value(it.key()) + '/' + key;
            QJsonObject record = it.value().toObject();
            if (record.contains("launcher")) record.insert("launcher", runtimes.value(record.value("launcher").toString()));
            QVERIFY(writeFile(path, it.value().isString() ? QByteArray("{") : QJsonDocument(record).toJson()));
            if (it.value().toString() == "unreadable") mode(path, 0);
        }
        if (how.contains("readonly")) mode(folders.value(how["readonly"].toString()), 0500);
        const QJsonArray starts = how["starts"].toArray();
        for (const QJsonValue &start : starts) {
            const QString state = start["folder"].toString();
            clear();
            if (state == "dangling") QVERIFY(QFile::link(prefix + "-nowhere", prefix));
            else if (state != "absent") QVERIFY(QDir().mkpath(prefix));
            if (state == "files") QVERIFY(writeFile(prefix + "/mine", "u"));
            if (state == "initialized" || state == "private-unreadable") QVERIFY(QDir().mkpath(prefix + "/private/etc"));
            if (state == "unreadable") mode(prefix, 0);
            if (state == "private-unreadable") mode(prefix + "/private", 0);
            QString error;
            const bool recorded = NightlyRuntime::recordRuntime(runtimes.value(start["runtime"].toString()), prefix, &error);
            QVERIFY2(recorded != start["refused"].toBool(), qPrintable(error));
            if (!recorded) continue;
            const QJsonValue expected = start["never_setuid"].toString() == "absent" ? QJsonValue(QJsonValue::Undefined) : start["never_setuid"];
            int records = 0;
            for (const QString &folder : folders)
                for (const QString &name : QDir(folder).entryList(QDir::Files)) {
                    const QJsonDocument record = QJsonDocument::fromJson(contents(folder + '/' + name));
                    if (!record.isObject()) continue; // a damaged one is left
                    ++records;
                    QCOMPARE(record.object().value("never_setuid"), expected);
                }
            QVERIFY(records > 0);
        }
    }
    void aNightlyWithoutItsManifestIsToldApartFromOneThatNeverHadOne() {
        const QString launcher = makeNightly(fakeDarling("exit 0")), data = LauncherDiscovery::dataRoot();
        const QString receipt = data + "/runtimes/" + kNightlyId + "/nightly-receipt.json";
        QProcessEnvironment env = dirty();
        env.insert("DPREFIX", QDir::homePath() + "/p");
        QFile::remove(LauncherLog::path());
        // installed before there were manifests: it starts, and the log says it is not checked
        QCOMPARE(NightlyRuntime::preflight(launcher, env), QString());
        QVERIFY(contents(LauncherLog::path()).contains("installed without a file manifest"));
        QFile::remove(QDir::homePath() + "/p.calls");
        QVERIFY(writeFile(receipt, "{\"manifest_sha256\":\"abc\"}"));
        QString problem = NightlyRuntime::preflight(launcher, env);
        QVERIFY2(problem.contains("Nothing was started") && problem.contains("cannot be read"), qPrintable(problem));
        QVERIFY(writeFile(receipt, "not json"));
        problem = NightlyRuntime::preflight(launcher, env);
        QVERIFY2(problem.contains("receipt"), qPrintable(problem));
        QVERIFY(!QFileInfo::exists(QDir::homePath() + "/p.calls")); // the launcher was not run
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
