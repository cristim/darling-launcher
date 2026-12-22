// SPDX-License-Identifier: GPL-3.0-or-later
#include "cli.h"
#include "displayprobe.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QFile>
#include <QLibrary>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QtTest>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <csignal>
#include <cstring>

class CliTest : public QObject {
    Q_OBJECT
    QProcessEnvironment environment(const QString &home) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", home); env.insert("XDG_CONFIG_HOME", home + "/config"); env.insert("XDG_CACHE_HOME", home + "/cache"); env.insert("XDG_DATA_HOME", home + "/data");
        env.remove("DISPLAY"); env.remove("WAYLAND_DISPLAY"); env.remove("WAYLAND_SOCKET"); env.remove("DARLING_LAUNCHER_HEADLESS"); env.remove("QT_QPA_PLATFORM");
        return env;
    }
private slots:
    void selection() {
        QProcessEnvironment env; int probes = 0;
        QString seenDisplay;
        auto desktop = [&](QStringList *, const QString &display) { ++probes; seenDisplay = display; return QString("xcb"); };
        QCOMPARE(LauncherCli::selectEntry({}, env, desktop).kind, LauncherCli::EntryKind::Gui); QCOMPARE(probes, 1);
        for (const auto &args : {QStringList{"--help"}, QStringList{"help"}, QStringList{"-h"}, QStringList{"--help-all"}, QStringList{"--mount-all", "--help"}, QStringList{"apps"}, QStringList{"--headless"}}) { probes = 0; QCOMPARE(LauncherCli::selectEntry(args, env, desktop).kind, LauncherCli::EntryKind::Cli); QCOMPARE(probes, 0); }
        QCOMPARE(LauncherCli::selectEntry({"--headless", "--headless", "libs", "--help"}, env, desktop).arguments, (QStringList{"libs", "--help"}));
        QCOMPARE(LauncherCli::selectEntry({"apps", "list", "--volume", "--headless", "/other"}, env, desktop).arguments, (QStringList{"apps", "list", "--volume", "--headless", "/other"}));
        env.insert("DARLING_LAUNCHER_HEADLESS", "1"); probes = 0; QCOMPARE(LauncherCli::selectEntry({}, env, desktop).kind, LauncherCli::EntryKind::Cli); QCOMPARE(probes, 0);
        env.insert("DARLING_LAUNCHER_HEADLESS", "0"); QCOMPARE(LauncherCli::selectEntry({}, env, desktop).kind, LauncherCli::EntryKind::Gui);
        env.insert("DARLING_LAUNCHER_HEADLESS", "invalid"); probes = 0; QCOMPARE(LauncherCli::selectEntry({"help"}, env, desktop).kind, LauncherCli::EntryKind::Error); QCOMPARE(probes, 0);
        QCOMPARE(LauncherCli::selectEntry({"libs", "--help"}, env, desktop).kind, LauncherCli::EntryKind::Error); QCOMPARE(probes, 0);
        env.remove("DARLING_LAUNCHER_HEADLESS");
        // Whatever is not ours goes to the GUI, where QApplication and the parser judge it.
        for (const auto &args : {QStringList{"--mount-all"}, QStringList{"-platform", "xcb", "--mount-all"}, QStringList{"--mount-all", "--platform", "wayland"}, QStringList{"-style", "Fusion"}, QStringList{"-title", "a", "-icon", "b", "-name", "c", "-testability"}, QStringList{"-platform"}, QStringList{"session"}, QStringList{"--unknown"}}) {
            probes = 0; QCOMPARE(LauncherCli::selectEntry(args, env, desktop).kind, LauncherCli::EntryKind::Gui); QCOMPARE(probes, 1);
        }
        QVERIFY(LauncherCli::parseMountAll({"launcher", "--mount-all"})); QVERIFY(!LauncherCli::parseMountAll({"launcher"}));
        for (const auto &args : {QStringList{"-display", ":7", "--mount-all"}, QStringList{"--mount-all", "--display", ":7"}}) { seenDisplay.clear(); QCOMPARE(LauncherCli::selectEntry(args, env, desktop).kind, LauncherCli::EntryKind::Gui); QCOMPARE(seenDisplay, QString(":7")); }
        seenDisplay = "stale"; LauncherCli::selectEntry({"--mount-all"}, env, desktop); QVERIFY(seenDisplay.isEmpty());
        const auto unavailable = LauncherCli::selectEntry({}, env, [](QStringList *, const QString &) { return QString(); }); QCOMPARE(unavailable.kind, LauncherCli::EntryKind::Cli);
        for (const auto &platform : {"offscreen", "minimal", "vnc:size=800x600", "xcb;offscreen"}) {
            for (const bool fromEnvironment : {false, true}) {
                QProcessEnvironment named; if (fromEnvironment) named.insert("QT_QPA_PLATFORM", platform);
                probes = 0;
                const auto entry = LauncherCli::selectEntry(fromEnvironment ? QStringList{} : QStringList{"-platform", platform}, named, desktop);
                QCOMPARE(entry.kind, LauncherCli::EntryKind::Gui); QCOMPARE(probes, 0); QVERIFY(entry.backend.isEmpty());
            }
        }
        for (const char *sub : {"nightly list", "nightly use <id>", "libs --help", "langid-import --help", "dyld-cache --help", "deps --help"}) QVERIFY(LauncherCli::helpText().contains(sub));
    }
    void nullReasonsDisplayProbe() {
        QTemporaryDir runtime; QVERIFY(runtime.isValid());
        const bool hadDisplay = qEnvironmentVariableIsSet("DISPLAY"), hadWayland = qEnvironmentVariableIsSet("WAYLAND_DISPLAY"), hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        const auto display = qgetenv("DISPLAY"), wayland = qgetenv("WAYLAND_DISPLAY"), runtimeDir = qgetenv("XDG_RUNTIME_DIR");
        auto restore = qScopeGuard([&] {
            if (hadDisplay) qputenv("DISPLAY", display); else qunsetenv("DISPLAY");
            if (hadWayland) qputenv("WAYLAND_DISPLAY", wayland); else qunsetenv("WAYLAND_DISPLAY");
            if (hadRuntime) qputenv("XDG_RUNTIME_DIR", runtimeDir); else qunsetenv("XDG_RUNTIME_DIR");
        });
        qunsetenv("DISPLAY"); qputenv("WAYLAND_DISPLAY", "missing-display"); qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
        QVERIFY(LauncherDisplay::availableBackend(nullptr).isEmpty());
        QStringList reasons; QVERIFY(LauncherDisplay::availableBackend(&reasons).isEmpty()); QVERIFY(!reasons.filter("xcb:").size());
        reasons.clear(); QVERIFY(LauncherDisplay::availableBackend(&reasons, ":97").isEmpty()); QVERIFY2(reasons.filter("xcb:").size() == 1, "an explicit -display must be probed even when DISPLAY is unset");
    }
    void platformOrder() {
        QCOMPARE(LauncherDisplay::orderedPlatforms("wayland;xcb", {"wayland", "xcb"}), QString("wayland;xcb"));
        QCOMPARE(LauncherDisplay::orderedPlatforms("xcb;wayland", {"wayland", "xcb"}), QString("xcb;wayland"));
        QCOMPARE(LauncherDisplay::orderedPlatforms("wayland:window-decoration=csd;eglfs;xcb:fontengine=freetype", {"wayland", "xcb"}), QString("wayland:window-decoration=csd;xcb:fontengine=freetype"));
        QCOMPARE(LauncherDisplay::orderedPlatforms("wayland;xcb", {"xcb"}), QString("xcb"));
        QCOMPARE(LauncherDisplay::orderedPlatforms("xcb", {"wayland", "xcb"}), QString("xcb"));
        QCOMPARE(LauncherDisplay::orderedPlatforms("eglfs", {"wayland", "xcb"}), QString("wayland;xcb"));
        QCOMPARE(LauncherDisplay::orderedPlatforms({}, {"wayland", "xcb"}), QString("wayland;xcb"));
        QVERIFY(LauncherDisplay::orderedPlatforms("xcb", {}).isEmpty());
    }
    void waylandListDropsInheritedSocket() {
        const bool hadSocket = qEnvironmentVariableIsSet("WAYLAND_SOCKET"), hadPlatform = qEnvironmentVariableIsSet("QT_QPA_PLATFORM");
        const auto socket = qgetenv("WAYLAND_SOCKET"), platform = qgetenv("QT_QPA_PLATFORM");
        auto restore = qScopeGuard([&] { if (hadSocket) qputenv("WAYLAND_SOCKET", socket); else qunsetenv("WAYLAND_SOCKET"); if (hadPlatform) qputenv("QT_QPA_PLATFORM", platform); else qunsetenv("QT_QPA_PLATFORM"); });
        qputenv("WAYLAND_SOCKET", "fixture-inherited-socket");
        LauncherCli::Entry entry; entry.kind = LauncherCli::EntryKind::Gui; entry.backend = "xcb;wayland:window-decoration=csd";
        LauncherCli::prepareGuiEnvironment(entry);
        QVERIFY(!qEnvironmentVariableIsSet("WAYLAND_SOCKET")); QCOMPARE(qgetenv("QT_QPA_PLATFORM"), entry.backend.toUtf8());
    }
    void guiEnvironment_data() { QTest::addColumn<QString>("mode"); for (const auto &mode : {"wayland", "xcb", "headless"}) QTest::newRow(mode) << QString(mode); }
    void guiEnvironment() {
        QFETCH(QString, mode);
        const bool hadSocket = qEnvironmentVariableIsSet("WAYLAND_SOCKET"), hadPlatform = qEnvironmentVariableIsSet("QT_QPA_PLATFORM");
        const auto socket = qgetenv("WAYLAND_SOCKET"), platform = qgetenv("QT_QPA_PLATFORM");
        auto restore = qScopeGuard([&] { if (hadSocket) qputenv("WAYLAND_SOCKET", socket); else qunsetenv("WAYLAND_SOCKET"); if (hadPlatform) qputenv("QT_QPA_PLATFORM", platform); else qunsetenv("QT_QPA_PLATFORM"); });
        qputenv("WAYLAND_SOCKET", "fixture-inherited-socket"); qputenv("QT_QPA_PLATFORM", "fixture-platform");
        LauncherCli::Entry entry; entry.kind = mode == "headless" ? LauncherCli::EntryKind::Cli : LauncherCli::EntryKind::Gui; entry.backend = mode == "xcb" ? "xcb" : "wayland";
        LauncherCli::prepareGuiEnvironment(entry);
        if (mode == "wayland") QVERIFY(!qEnvironmentVariableIsSet("WAYLAND_SOCKET"));
        else QCOMPARE(qgetenv("WAYLAND_SOCKET"), QByteArray("fixture-inherited-socket"));
        QCOMPARE(qgetenv("QT_QPA_PLATFORM"), mode == "headless" ? QByteArray("fixture-platform") : entry.backend.toUtf8());
    }
    void startup_data() {
        QTest::addColumn<QString>("mode"); for (const auto &mode : {"none", "empty", "stale-x", "remote-x", "dead-wayland", "help", "flag", "env", "env-invalid", "env-invalid-libs", "headless-libs-help", "headless-frameworks-help", "headless-system-resources-help", "mount-help", "help-all", "unknown", "session-unsupported", "mount-headless", "apps-list", "apps-list-env", "apps-list-root-symlink", "apps-list-empty", "apps-list-invalid-root", "apps-list-missing-root", "apps-list-no-option", "apps-list-no-value", "apps-list-unknown-option", "apps-list-duplicate", "apps-list-extra", "apps-list-smuggled-headless", "apps-list-unrepresentable-name", "apps-list-unreadable-layout", "apps-list-unreadable-nested"}) QTest::newRow(mode) << QString(mode);
    }
    void startup() {
        QFETCH(QString, mode); QTemporaryDir home; QVERIFY(home.isValid()); auto env = environment(home.path()); QStringList arguments;
        if (mode == "empty") { env.insert("DISPLAY", ""); env.insert("WAYLAND_DISPLAY", ""); }
        if (mode == "stale-x") env.insert("DISPLAY", ":65530");
        if (mode == "remote-x") env.insert("DISPLAY", "192.0.2.1:0");
        if (mode == "dead-wayland") { env.insert("WAYLAND_DISPLAY", "missing-display"); env.insert("XDG_RUNTIME_DIR", home.path()); }
        if (mode == "help") arguments << "--help";
        if (mode == "help-all") arguments << "--help-all";
        if (mode == "mount-help") arguments << "--mount-all" << "--help";
        if (mode == "flag") { arguments << "--headless"; env.insert("DISPLAY", ":0"); }
        if (mode == "env") { env.insert("DARLING_LAUNCHER_HEADLESS", "1"); env.insert("DISPLAY", ":0"); }
        if (mode == "env-invalid") env.insert("DARLING_LAUNCHER_HEADLESS", "");
        if (mode == "env-invalid-libs") { env.insert("DARLING_LAUNCHER_HEADLESS", "invalid"); arguments << "libs" << "--help"; }
        if (mode == "headless-libs-help") { arguments << "--headless" << "libs" << "--help"; env.insert("DISPLAY", ":0"); }
        if (mode == "headless-frameworks-help") arguments << "--headless" << "frameworks-import" << "--help";
        if (mode == "headless-system-resources-help") arguments << "--headless" << "system-resources-import" << "--help";
        if (mode == "unknown") arguments << "apps" << "launch";
        if (mode == "session-unsupported") arguments << "session";
        if (mode == "mount-headless") arguments << "--headless" << "--mount-all";
        // A CLI run must not load any Qt platform plugin; a run that probes needs no platform named.
        if (!QStringList{"none", "empty", "stale-x", "remote-x", "dead-wayland", "session-unsupported"}.contains(mode)) env.insert("QT_QPA_PLATFORM", "invalid-cli-fixture-platform");
        int rawAppsFd = -1; QByteArray rawName; bool rawNameCreated = false;
        QString restricted; mode_t restrictedMode = 0;
        const auto restorePermissions = qScopeGuard([&] { if (!restricted.isEmpty()) ::chmod(QFile::encodeName(restricted).constData(), restrictedMode); });
        const auto closeRawAppsFd = qScopeGuard([&] { if (rawAppsFd >= 0) ::close(rawAppsFd); });
        const auto removeRawName = qScopeGuard([&] { if (rawAppsFd >= 0 && rawNameCreated) ::unlinkat(rawAppsFd, rawName.constData(), AT_REMOVEDIR); });
        if (mode.startsWith("apps-list")) {
            const QString volume = home.path() + "/source";
            const bool permissionFixture = mode == "apps-list-unreadable-layout" || mode == "apps-list-unreadable-nested";
            if (mode == "apps-list" || mode == "apps-list-env" || mode == "apps-list-root-symlink" || mode == "apps-list-empty" || mode == "apps-list-unknown-option" || mode == "apps-list-duplicate" || mode == "apps-list-extra" || mode == "apps-list-smuggled-headless" || mode == "apps-list-unrepresentable-name" || permissionFixture) {
                QVERIFY(QDir().mkpath(volume + "/System/Library"));
                if (mode == "apps-list" || mode == "apps-list-env" || mode == "apps-list-root-symlink" || mode == "apps-list-smuggled-headless" || mode == "apps-list-unrepresentable-name" || permissionFixture) {
                    QVERIFY(QDir().mkpath(volume + "/Applications/Alpha.app"));
                    QVERIFY(QDir().mkpath(volume + "/System/Applications/Zeta.app"));
                } else QVERIFY(QDir().mkpath(volume + "/Applications"));
            } else if (mode == "apps-list-invalid-root") QVERIFY(QDir().mkpath(volume));
            QString selectedVolume = volume;
            if (mode == "apps-list-root-symlink") { selectedVolume = home.path() + "/source-link"; QVERIFY(QFile::link(volume, selectedVolume)); }
            if (permissionFixture) {
                const QString blocked = mode == "apps-list-unreadable-layout" ? volume + "/System" : volume + "/Applications/Restricted";
                if (mode == "apps-list-unreadable-nested") QVERIFY(QDir().mkpath(blocked + "/Hidden.app"));
                struct stat info{}; QCOMPARE(::stat(QFile::encodeName(blocked).constData(), &info), 0);
                restrictedMode = info.st_mode & 07777; restricted = blocked;
                QCOMPARE(::chmod(QFile::encodeName(restricted).constData(), 0), 0);
                if (::faccessat(AT_FDCWD, QFile::encodeName(restricted).constData(), R_OK | X_OK, AT_EACCESS) == 0)
                    QSKIP("Effective access still permits the restricted fixture directory");
                QCOMPARE(errno, EACCES);
            }
            if (mode == "apps-list-unrepresentable-name") {
                const QByteArray appsPath = QFile::encodeName(volume + "/Applications");
                rawAppsFd = ::open(appsPath.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                QVERIFY(rawAppsFd >= 0);
                rawName = QByteArray("Invalid\xff.app", 12);
                QVERIFY(::mkdirat(rawAppsFd, rawName.constData(), 0700) == 0);
                rawNameCreated = true;
            }
            if (mode == "apps-list-smuggled-headless") {
                arguments << "apps" << "list" << "--volume" << "--headless" << selectedVolume;
            } else {
                if (mode == "apps-list-env") env.insert("DARLING_LAUNCHER_HEADLESS", "1");
                else arguments << "--headless";
                arguments << "apps" << "list";
                if (mode == "apps-list-no-value") arguments << "--volume";
                else if (mode != "apps-list-no-option") {
                    arguments << (mode == "apps-list-unknown-option" ? "--source" : "--volume");
                    arguments << (mode == "apps-list-missing-root" ? home.path() + "/missing" : selectedVolume);
                }
                if (mode == "apps-list-duplicate") arguments << "--volume" << volume;
                if (mode == "apps-list-extra") arguments << "extra";
            }
        }
        const auto homeEntriesBefore = QDir(home.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        QProcess process; process.setProcessEnvironment(env); process.setWorkingDirectory(home.path()); process.start(LAUNCHER_EXECUTABLE, arguments);
        QVERIFY(process.waitForFinished(10000)); QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        const bool appList = mode.startsWith("apps-list");
        const bool appListSuccess = mode == "apps-list" || mode == "apps-list-env" || mode == "apps-list-root-symlink" || mode == "apps-list-empty";
        const bool appListOperationalFailure = mode == "apps-list-unrepresentable-name" || mode == "apps-list-unreadable-layout" || mode == "apps-list-unreadable-nested";
        const bool rejected = mode == "env-invalid" || mode == "env-invalid-libs" || mode == "unknown" || mode == "session-unsupported" || mode == "mount-headless";
        const int expectedExit = appList ? (appListSuccess ? 0 : (appListOperationalFailure ? 3 : 2)) : (rejected ? 2 : 0);
        QCOMPARE(process.exitCode(), expectedExit); const auto output = process.readAllStandardOutput();
        if (appList) {
            const auto document = QJsonDocument::fromJson(output); QVERIFY(document.isObject());
            const auto result = document.object();
            QVERIFY(result.value("ok").isBool()); QVERIFY(result.value("exitCode").isDouble());
            QCOMPARE(result.value("ok").toBool(), appListSuccess);
            QCOMPARE(result.value("exitCode").toInt(-1), expectedExit);
            if (appListSuccess) {
                QVERIFY(result.value("data").isObject());
                const auto data = result.value("data").toObject(); QVERIFY(data.value("apps").isArray());
                QStringList bundles;
                for (const auto &value : data.value("apps").toArray()) bundles << value.toString();
                const QStringList expected = mode == "apps-list-empty" ? QStringList{} : QStringList{"Applications/Alpha.app", "System/Applications/Zeta.app"};
                QCOMPARE(bundles, expected);
            } else { QCOMPARE(result.value("error").toObject().value("code").toString(), appListOperationalFailure ? QString("source-unavailable") : QString("invalid-input")); QVERIFY(!result.contains("data")); QVERIFY(!output.contains("Alpha.app")); }
        } else if (rejected) { const auto document = QJsonDocument::fromJson(output); QVERIFY(document.isObject()); const auto result = document.object(); QVERIFY(result.value("ok").isBool()); QVERIFY(result.value("exitCode").isDouble()); QVERIFY(!result.value("ok").toBool()); QCOMPARE(result.value("exitCode").toInt(-1), expectedExit); QCOMPARE(result.value("error").toObject().value("code").toString(), QString("invalid-input")); }
        else if (mode == "headless-libs-help") QVERIFY(output.startsWith("usage: darling-launcher libs"));
        else if (mode == "headless-frameworks-help") QVERIFY(output.startsWith("usage: darling-launcher frameworks-import "));
        else if (mode == "headless-system-resources-help") QVERIFY(output.startsWith("usage: darling-launcher system-resources-import "));
        else { QVERIFY(output.startsWith("Usage: darling-launcher")); for (const char *sub : {"nightly", "libs", "langid-import", "frameworks-import", "system-resources-import", "dyld-cache"}) QVERIFY(output.contains(sub)); }
        QVERIFY(!process.readAllStandardError().contains("Could not load the Qt platform plugin"));
        QCOMPARE(QDir(home.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot), homeEntriesBefore);
    }
    void rawArgument_data() {
        QTest::addColumn<bool>("lossy"); QTest::addColumn<bool>("libsSubcommand");
        QTest::newRow("invalid-byte-collision") << true << false;
        QTest::newRow("invalid-byte-libs") << true << true;
        QTest::newRow("unicode-path") << false << false;
    }
    void rawArgument() {
        QFETCH(bool, lossy); QFETCH(bool, libsSubcommand); QTemporaryDir home; QVERIFY(home.isValid());
        const QString volume = home.path() + (lossy ? QString("/source-\ufffd") : QString("/source-Café"));
        const QString bundle = lossy ? "ReplacementCollision.app" : "UnicodeControl.app";
        QVERIFY(QDir().mkpath(volume + "/System/Library")); QVERIFY(QDir().mkpath(volume + "/Applications/" + bundle));
        const QByteArray rawVolume = lossy ? QFile::encodeName(home.path() + "/source-") + QByteArray(1, char(0xff)) : QFile::encodeName(volume);
        QCOMPARE(QString::fromLocal8Bit(rawVolume), volume);
        const auto before = QDir(home.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        auto env = environment(home.path()); env.insert("LC_ALL", "C.UTF-8");
        QList<QByteArray> argumentBytes = libsSubcommand ? QList<QByteArray>{QFile::encodeName(LAUNCHER_EXECUTABLE), "libs", "list", "--prefix", rawVolume} : QList<QByteArray>{QFile::encodeName(LAUNCHER_EXECUTABLE), "--headless", "apps", "list", "--volume", rawVolume};
        QList<QByteArray> environmentBytes;
        for (const auto &entry : env.toStringList()) environmentBytes << entry.toLocal8Bit();
        QList<char *> arguments, variables;
        for (auto &argument : argumentBytes) arguments << argument.data(); arguments << nullptr;
        for (auto &variable : environmentBytes) variables << variable.data(); variables << nullptr;
        const char *executable = argumentBytes.first().constData(); char **argumentVector = arguments.data(), **environmentVector = variables.data();
        QProcess process; auto stop = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); } });
        process.setProcessEnvironment(env); process.setWorkingDirectory(home.path());
        process.setChildProcessModifier([=] { ::execve(executable, argumentVector, environmentVector); _exit(127); });
        process.start(LAUNCHER_EXECUTABLE, QStringList{}); QVERIFY(process.waitForStarted(1000));
        QByteArray output, errors; QElapsedTimer clock; clock.start(); bool exceeded = false;
        do {
            process.waitForFinished(50); output += process.readAllStandardOutput(); errors += process.readAllStandardError();
            if (output.size() + errors.size() > 65536) { exceeded = true; break; }
        } while (process.state() != QProcess::NotRunning && clock.elapsed() < 5000);
        QVERIFY(!exceeded); QCOMPARE(process.state(), QProcess::NotRunning); QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        const int expectedExit = lossy ? 2 : 0; QCOMPARE(process.exitCode(), expectedExit);
        const auto document = QJsonDocument::fromJson(output); QVERIFY(document.isObject()); const auto result = document.object();
        QVERIFY(result.value("ok").isBool()); QCOMPARE(result.value("ok").toBool(), !lossy);
        QVERIFY(result.value("exitCode").isDouble()); QCOMPARE(result.value("exitCode").toInt(-1), expectedExit);
        if (lossy) { QCOMPARE(result.value("error").toObject().value("code").toString(), QString("invalid-input")); QVERIFY(!result.contains("data")); QVERIFY(!output.contains(bundle.toUtf8())); }
        else { QVERIFY(result.value("data").isObject()); const auto apps = result.value("data").toObject().value("apps"); QVERIFY(apps.isArray()); QCOMPARE(apps.toArray(), QJsonArray{QString("Applications/") + bundle}); }
        QVERIFY(!errors.contains("Could not load the Qt platform plugin"));
        QCOMPARE(QDir(home.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot), before);
    }
    void silentDisplay_data() { QTest::addColumn<bool>("stopParent"); QTest::newRow("named-display-poisoned-socket") << false; QTest::newRow("parent-exit") << true; }
    void silentDisplay() {
        QFETCH(bool, stopParent); QLibrary wayland("libwayland-client.so.0"); if (!wayland.load()) QSKIP("Wayland client library absent; startup fallback fixtures still apply.");
        QTemporaryDir home("/tmp/darling-launcher-display-XXXXXX"); QVERIFY2(home.isValid(), qPrintable(home.errorString())); QLocalServer server;
        const QString socketPath = home.path() + "/display"; const auto socketBytes = QFile::encodeName(socketPath);
        auto diagnostic = [&] { return QString("Qt temp path: %1; socket path: %2; encoded length: %3; server error: %4").arg(QDir::tempPath(), socketPath).arg(socketBytes.size()).arg(server.errorString()); };
        QVERIFY2(socketBytes.size() + 2 <= qsizetype(sizeof(sockaddr_un{}.sun_path)), qPrintable(diagnostic()));
        QVERIFY2(server.listen(socketPath), qPrintable(diagnostic()));
        auto env = environment(home.path()); env.insert("WAYLAND_DISPLAY", "display"); env.insert("WAYLAND_SOCKET", "999999"); env.insert("XDG_RUNTIME_DIR", home.path());
        QProcess process; auto stop = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); } }); process.setProcessEnvironment(env); process.start(LAUNCHER_EXECUTABLE, QStringList{}); QVERIFY(process.waitForStarted());
        QTRY_VERIFY_WITH_TIMEOUT(server.hasPendingConnections(), 3000); auto *connection = server.nextPendingConnection(); QVERIFY(connection); connection->setParent(&server);
        QFile children("/proc/" + QString::number(process.processId()) + "/task/" + QString::number(process.processId()) + "/children"); QVERIFY(children.open(QIODevice::ReadOnly)); const QString child = QString::fromUtf8(children.readAll()).trimmed().section(' ', 0, 0); QVERIFY(!child.isEmpty());
        if (stopParent) { process.kill(); QVERIFY(process.waitForFinished(2000)); }
        else { QVERIFY(process.waitForFinished(5000)); QCOMPARE(process.exitCode(), 0); QVERIFY(process.readAllStandardOutput().startsWith("Usage: darling-launcher")); }
        auto ended = [&] { QFile status("/proc/" + child + "/status"); return !status.open(QIODevice::ReadOnly) || status.readAll().contains("State:\tZ"); }; QTRY_VERIFY_WITH_TIMEOUT(ended(), 4500);
    }
    void guiPath_data() {
        QTest::addColumn<bool>("fromEnvironment");
        QTest::newRow("platform-option") << false; QTest::newRow("platform-environment") << true;
    }
    void guiPath() {
        // Offscreen needs no display. The unknown option stops the run in the GUI's parser, before the window exists.
        QFETCH(bool, fromEnvironment); QTemporaryDir home; QVERIFY(home.isValid());
        auto env = environment(home.path()); QStringList arguments{"-style", "Fusion", "-qwindowtitle", "title", "--mount-all", "--bogus"};
        if (fromEnvironment) env.insert("QT_QPA_PLATFORM", "offscreen"); else arguments = QStringList{"-platform", "offscreen"} + arguments;
        QProcess process; process.setProcessEnvironment(env); process.start(LAUNCHER_EXECUTABLE, arguments);
        QVERIFY(process.waitForFinished(10000)); QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 1);
        const auto errors = process.readAllStandardError();
        QVERIFY2(errors.contains("Unknown option 'bogus'"), errors.constData()); QVERIFY(process.readAllStandardOutput().isEmpty());
    }
    void textCommands_data() {
        QTest::addColumn<QStringList>("arguments"); QTest::addColumn<int>("code"); QTest::addColumn<QByteArray>("message");
        QTest::newRow("langid-usage") << QStringList{"langid-import", "--bogus"} << 2 << QByteArray("usage: darling-launcher langid-import");
        QTest::newRow("langid-failure") << QStringList{"--headless", "langid-import", "--volume", "missing", "--prefix", "missing"} << 1 << QByteArray();
        QTest::newRow("dyld-cache-usage") << QStringList{"--headless", "dyld-cache"} << 2 << QByteArray("usage error: missing verb");
        QTest::newRow("nightly-usage") << QStringList{"--headless", "nightly"} << 2 << QByteArray("usage: darling-launcher nightly list");
        QTest::newRow("deps-usage") << QStringList{"--headless", "deps"} << 2 << QByteArray("usage error: the verbs are check and import");
    }
    void textCommands() {
        QFETCH(QStringList, arguments); QFETCH(int, code); QFETCH(QByteArray, message); QTemporaryDir home; QVERIFY(home.isValid());
        QProcess process; process.setProcessEnvironment(environment(home.path())); process.setWorkingDirectory(home.path()); process.start(LAUNCHER_EXECUTABLE, arguments);
        QVERIFY(process.waitForFinished(10000)); QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), code);
        const auto errors = process.readAllStandardError(); QVERIFY(!errors.isEmpty()); QVERIFY2(errors.startsWith(message), errors.constData());
    }
    void waylandProbeSucceeds() {
        QLibrary wayland("libwayland-client.so.0"); if (!wayland.load()) QSKIP("Wayland client library absent.");
        QTemporaryDir home("/tmp/darling-launcher-display-XXXXXX"); QVERIFY(home.isValid()); QLocalServer server;
        QVERIFY2(server.listen(home.path() + "/display"), qPrintable(server.errorString()));
        auto env = environment(home.path()); env.insert("WAYLAND_DISPLAY", server.fullServerName());
        QProcess process; auto stop = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); } });
        process.setProcessEnvironment(env); process.start(LAUNCHER_EXECUTABLE, {"--internal-display-probe=wayland"});
        QVERIFY(server.waitForNewConnection(3000)); auto *connection = server.nextPendingConnection(); QVERIFY(connection);
        // The round trip is one wl_display.sync request: object, size and opcode, new callback id.
        QByteArray request; while (request.size() < 12 && connection->waitForReadyRead(2000)) request += connection->readAll();
        QCOMPARE(request.size(), 12);
        quint32 callback; std::memcpy(&callback, request.constData() + 8, sizeof callback);
        const quint32 done[3]{callback, 12u << 16, 0}; // wl_callback.done
        connection->write(reinterpret_cast<const char *>(done), sizeof done); QVERIFY(connection->waitForBytesWritten(2000));
        QVERIFY(process.waitForFinished(5000)); QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 0);
    }
    void stalledScan_data() { QTest::addColumn<int>("number"); QTest::newRow("sigint") << int(SIGINT); QTest::newRow("sigterm") << int(SIGTERM); }
    void stalledScan() {
        QFETCH(int, number); QTemporaryDir home; QVERIFY(home.isValid());
        const QString volume = home.path() + "/source"; QVERIFY(QDir().mkpath(volume + "/System/Library")); QVERIFY(QDir().mkpath(volume + "/Applications"));
        auto env = environment(home.path()); env.insert("LD_PRELOAD", STALL_SHIM);
        QProcess process; auto stop = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); } });
        process.setProcessEnvironment(env); process.setReadChannel(QProcess::StandardError); process.start(LAUNCHER_EXECUTABLE, {"--headless", "apps", "list", "--volume", volume});
        QByteArray errors; while (!errors.contains("stalled") && process.waitForReadyRead(5000)) errors += process.readAllStandardError();
        QVERIFY2(errors.contains("stalled"), errors.constData());
        QCOMPARE(::kill(process.processId(), number), 0); QVERIFY(process.waitForFinished(5000));
        QCOMPARE(process.exitStatus(), QProcess::CrashExit); QCOMPARE(process.exitCode(), number); QVERIFY(process.readAllStandardOutput().isEmpty());
    }
    void directOutput_data() {
        QTest::addColumn<QString>("mode"); for (const auto &mode : {"drain", "sigint", "sigterm", "closed", "closed-sigpipe-ignored"}) QTest::newRow(mode) << QString(mode);
    }
    void directOutput() {
        QFETCH(QString, mode); QTemporaryDir home; QVERIFY(home.isValid());
        int pipeFds[2]; QCOMPARE(::pipe2(pipeFds, O_CLOEXEC | O_NONBLOCK), 0);
        auto close = qScopeGuard([&] { for (const int fd : pipeFds) if (fd >= 0) ::close(fd); });
        const int capacity = fcntl(pipeFds[0], F_SETPIPE_SZ, 4096); QVERIFY(capacity > 0);
        const QByteArray filler(capacity, 'x');
        const bool closed = mode.startsWith("closed");
        if (closed) { ::close(pipeFds[0]); pipeFds[0] = -1; }
        else QCOMPARE(::write(pipeFds[1], filler.constData(), filler.size()), filler.size());
        const int writerFlags = fcntl(pipeFds[1], F_GETFL); QVERIFY(writerFlags >= 0); QCOMPARE(fcntl(pipeFds[1], F_SETFL, writerFlags & ~O_NONBLOCK), 0);
        QProcess process; auto stop = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); } });
        process.setProcessEnvironment(environment(home.path())); process.setChildProcessModifier([&] { if (::dup2(pipeFds[1], STDOUT_FILENO) < 0) _exit(127); });
        // QProcess resets SIGPIPE to its default in the child, so only a shell trap can hand it over ignored.
        if (mode == "closed-sigpipe-ignored") process.start("/bin/sh", {"-c", "trap '' PIPE; exec \"$0\" --help", LAUNCHER_EXECUTABLE});
        else process.start(LAUNCHER_EXECUTABLE, {"--help"});
        QVERIFY(process.waitForStarted()); ::close(pipeFds[1]); pipeFds[1] = -1;
        // The full pipe holds the process in its write, and default signal actions apply at any point before that.
        if (mode == "sigint" || mode == "sigterm") {
            const int number = mode == "sigint" ? SIGINT : SIGTERM;
            QCOMPARE(::kill(process.processId(), number), 0); QVERIFY(process.waitForFinished(5000));
            QCOMPARE(process.exitStatus(), QProcess::CrashExit); QCOMPARE(process.exitCode(), number); return;
        }
        if (closed) {
            QVERIFY(process.waitForFinished(5000));
            if (mode == "closed") { QCOMPARE(process.exitStatus(), QProcess::CrashExit); QCOMPARE(process.exitCode(), int(SIGPIPE)); }
            else { QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 4); }
            return;
        }
        QByteArray bytes; QElapsedTimer clock; clock.start();
        while (clock.elapsed() < 5000) { char buffer[8192]; const auto count = ::read(pipeFds[0], buffer, sizeof buffer); if (count > 0) bytes.append(buffer, count); QTest::qWait(5); if (process.state() == QProcess::NotRunning && count == 0) break; }
        QCOMPARE(process.state(), QProcess::NotRunning); QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 0);
        QVERIFY(bytes.startsWith(filler)); bytes.remove(0, capacity);
        QCOMPARE(bytes, LauncherCli::helpText().toUtf8());
    }
};
QTEST_GUILESS_MAIN(CliTest)
#include "cli_test.moc"
