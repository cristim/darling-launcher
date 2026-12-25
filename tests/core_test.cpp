// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "langidcli.h"
#include "frameworkscli.h"
#include "systemresourcescli.h"
#include "safefs.h"
#include "frameworkresources.h"
#include "systemresources.h"
#include "sources.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <QScopeGuard>
#include "prefixstate.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

static QString bareRuntime() {
    static QTemporaryDir dir;
    QDir().mkpath(dir.path() + "/System/Library");
    return dir.path();
}
class CoreTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("DARLING_INSTALL_PREFIX", bareRuntime().toUtf8()); }
    void trashAndRestore() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString prefix = temporary.path() + "/prefix", bundle = "Applications/Test.app";
        QVERIFY(QDir().mkpath(prefix + '/' + bundle));
        QFile data(prefix + '/' + bundle + "/private.txt"); QVERIFY(data.open(QIODevice::WriteOnly)); data.write("private fixture"); data.close();
        QJsonObject record{{"bundle", bundle}, {"name", "Test"}, {"chain", QJsonArray{QJsonObject{{"library", "/usr/lib/fixture"}}}}};
        QString error; QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{record}}}, &error));
        LauncherCore::TrashReceipt receipt;
        QVERIFY(!LauncherCore::trashApp(prefix, "Applications/../Test.app", &error));
        QVERIFY(!LauncherCore::trashApp(prefix, "Applications/Unknown.app", &error));
        QVERIFY(LauncherCore::trashApp(prefix, bundle, &error, &receipt));
        QVERIFY(!QFileInfo::exists(data.fileName())); QVERIFY(QFileInfo::exists(receipt.trashedPath + "/private.txt"));
        QVERIFY(LauncherCore::loadCatalog(prefix).value("apps").toArray().isEmpty());
        QVERIFY(QDir().mkpath(prefix + '/' + bundle)); QVERIFY(!LauncherCore::restoreApp(receipt, &error));
        QVERIFY(QDir(prefix + '/' + bundle).removeRecursively());
        QVERIFY(LauncherCore::restoreApp(receipt, &error)); QVERIFY(QFileInfo::exists(data.fileName()));
        QCOMPARE(LauncherCore::loadCatalog(prefix).value("apps").toArray().first().toObject(), record);
        QVERIFY(!LauncherCore::restoreApp(receipt, &error));
        QVERIFY(QDir().mkpath(temporary.path() + "/outside"));
        QVERIFY(QDir(prefix + "/.darling-launcher/trash").removeRecursively());
        QVERIFY(QFile::link(temporary.path() + "/outside", prefix + "/.darling-launcher/trash"));
        QVERIFY(!LauncherCore::trashApp(prefix, bundle, &error)); QVERIFY(QFileInfo::exists(data.fileName()));
        QVERIFY(QDir(temporary.path() + "/outside").entryList(QDir::NoDotAndDotDot | QDir::AllEntries).isEmpty());
    }

    void mountedSourcesAndContent() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString first = temporary.path() + "/one volume", second = temporary.path() + "/two", recovery = temporary.path() + "/recovery";
        QVERIFY(QDir().mkpath(first + "/root/System/Applications")); QVERIFY(QDir().mkpath(first + "/root/System/Library"));
        QVERIFY(QDir().mkpath(second + "/usr/lib")); QVERIFY(QDir().mkpath(recovery + "/root/Recovery"));
        QByteArray escaped = first.toUtf8(); escaped.replace(" ", "\\040");
        QByteArray metadata = "10 1 0:3 / " + escaped + " ro,nosuid,nodev,noexec - fuse /dev/synthetic1 ro\n";
        metadata += "11 1 0:4 / " + second.toUtf8() + " ro - apfs /dev/synthetic1 ro\n";
        metadata += "12 1 0:5 / " + recovery.toUtf8() + " ro - fuse /dev/synthetic2 ro\n";
        auto mounts = LauncherSources::parseMountInfo(metadata); QCOMPARE(mounts.size(), 3); QCOMPARE(mounts.first().path, first);
        auto candidates = LauncherSources::candidates(mounts, "/dev/synthetic1"); QCOMPARE(candidates.size(), 2);
        auto wrapped = candidates.first(); QCOMPARE(wrapped.root, first + "/root"); QVERIFY(wrapped.apps); QVERIFY(wrapped.libraries); QVERIFY(wrapped.readOnly);
        QVERIFY(candidates.last().libraries); QVERIFY(!candidates.last().apps);
        QCOMPARE(LauncherSources::automaticSource(candidates, ""), QString());
        QCOMPARE(LauncherSources::automaticSource(candidates, second), second);
        QCOMPARE(LauncherSources::automaticSource({wrapped}, ""), wrapped.root);
        auto unsuitable = LauncherSources::candidates(mounts, "/dev/synthetic2"); QCOMPARE(unsuitable.size(), 1); QVERIFY(unsuitable.first().readable); QVERIFY(!unsuitable.first().usable());
        QVERIFY(LauncherSources::candidates(mounts, "/dev/missing").isEmpty());
        QVERIFY(LauncherSources::parseMountInfo("malformed").isEmpty());
        QVERIFY(QDir().mkpath(temporary.path() + "/outside/Library"));
        QVERIFY(QFile::link(temporary.path() + "/outside", recovery + "/System"));
        QVERIFY(!LauncherSources::candidates(mounts, "/dev/synthetic2").first().usable());
        mounts.append({temporary.path() + "/missing", "/dev/synthetic1", "fuse", true});
        QVERIFY(!LauncherSources::candidates(mounts, "/dev/synthetic1").first().readable);
    }
    void appMetadataAndSizes() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString app = temporary.path() + "/Applications/Fallback.app";
        QVERIFY(QDir().mkpath(app + "/Contents/Resources"));
        QFile plist(app + "/Contents/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly));
        QByteArray metadata = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleDisplayName</key><string>Friendly Name</string><key>CFBundleIconFile</key><string>AppIcon</string></dict></plist>";
        plist.write(metadata); plist.close();
        QFile icon(app + "/Contents/Resources/AppIcon.icns"); QVERIFY(icon.open(QIODevice::WriteOnly)); icon.write("synthetic image resource"); icon.close();
        auto preview = LauncherCore::appPreview(temporary.path(), "Applications/Fallback.app");
        QCOMPARE(preview.name, "Friendly Name"); QCOMPARE(preview.relativeBundle, "Applications/Fallback.app");
        QCOMPARE(preview.iconPath, icon.fileName()); QCOMPARE(preview.bytes, quint64(metadata.size() + 24));
        QVERIFY(QFile::remove(icon.fileName()));
        QFile outside(temporary.path() + "/outside.icns"); QVERIFY(outside.open(QIODevice::WriteOnly)); outside.write("private"); outside.close();
        QVERIFY(QFile::link(outside.fileName(), icon.fileName()));
        preview = LauncherCore::appPreview(temporary.path(), "Applications/Fallback.app");
        QVERIFY(preview.iconPath.isEmpty()); QCOMPARE(preview.bytes, quint64(metadata.size()));
        QVERIFY(LauncherCore::appPreview(temporary.path(), "../outside.app").relativeBundle.isEmpty());
    }
    void diagnosis() {
        auto result = LauncherCore::diagnose("dyld: Symbol not found: _Example\n  Referenced from: /Applications/Notes.app/Contents/MacOS/Notes\n  Expected in: /System/Library/Frameworks/Example.framework/Versions/A/Example\n");
        QCOMPARE(result.symbol, "_Example");
        QCOMPARE(result.expectedIn, "/System/Library/Frameworks/Example.framework/Versions/A/Example");
        QVERIFY(!LauncherCore::diagnose("unrelated crash").valid());
        auto library = LauncherCore::diagnose("dyld: Library not loaded: /System/Library/PrivateFrameworks/Calculate.framework/Versions/A/Calculate\n  Referenced from: /Applications/Calculator.app/Contents/MacOS/Calculator\n  Reason: image not found\n");
        QVERIFY(library.valid()); QVERIFY(library.missingLibrary); QVERIFY(library.symbol.isEmpty());
        QCOMPARE(library.expectedIn, "/System/Library/PrivateFrameworks/Calculate.framework/Versions/A/Calculate");
        QVERIFY(!LauncherCore::diagnose("Library not loaded: /usr/lib/test\nReferenced from: /Applications/Test\nReason: incompatible architecture").valid());
    }
    void mountLayout() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QVERIFY(!LauncherCore::looksLikeMacVolume(temporary.path()));
        QVERIFY(QDir().mkpath(temporary.path() + "/System/Library"));
        QVERIFY(QDir().mkpath(temporary.path() + "/System/Applications"));
        QVERIFY(LauncherCore::looksLikeMacVolume(temporary.path()));
    }
    void libraryImportAndConfinement() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(volume + "/usr/lib")); QVERIFY(QDir().mkpath(prefix));
        QFile source(volume + "/usr/lib/libExample.dylib"); QVERIFY(source.open(QIODevice::WriteOnly)); source.write("fixture"); source.close();
        QString error;
        QVERIFY2(LauncherCore::importLibrary(volume, prefix, bareRuntime(), "/usr/lib/libExample.dylib", &error), qPrintable(error));
        QFile imported(prefix + "/usr/lib/libExample.dylib"); QVERIFY(imported.open(QIODevice::ReadOnly)); QCOMPARE(imported.readAll(), QByteArray("fixture"));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(), "/usr/lib/../../escape", &error));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(), "/usr/lib/libExample.dylib", &error));
        QVERIFY(QDir().mkpath(volume + "/System/Library/Frameworks"));
        QVERIFY(QFile::link(temporary.path() + "/outside", volume + "/System/Library/Frameworks/Bad.framework"));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(),
            "/System/Library/Frameworks/Bad.framework/Versions/A/Bad", &error));
        QVERIFY(QDir().mkpath(volume + "/Library/Frameworks/Good.framework"));
        QFile good(volume + "/Library/Frameworks/Good.framework/Good"); QVERIFY(good.open(QIODevice::WriteOnly)); good.write("fixture"); good.close();
        QVERIFY(QFile::link(temporary.path(), prefix + "/Library"));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(),
            "/Library/Frameworks/Good.framework/Good", &error));
        QVERIFY(QFile::remove(prefix + "/Library"));
        QVERIFY2(LauncherCore::importLibrary(volume, prefix, bareRuntime(),
            "/Library/Frameworks/Good.framework/Good", &error), qPrintable(error));
        QVERIFY(QFileInfo::exists(prefix + "/Library/Frameworks/Good.framework/Good"));
        QVERIFY(QDir().mkpath(volume + "/System/Library/PrivateFrameworks/Calculate.framework/Versions/A/Resources"));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(), "/System/Library/PrivateFrameworks/Calculate.framework/Versions/A/Calculate", &error));
        QVERIFY(error.contains("no standalone library file"));
        QVERIFY(!QFileInfo::exists(prefix + "/System/Library/PrivateFrameworks/Calculate.framework"));
    }
    void everyImportRefusesARunningOrLockedPrefix_data() {
        QTest::addColumn<bool>("running");
        QTest::newRow("running") << true;
        QTest::newRow("locked") << false;
    }
    void everyImportRefusesARunningOrLockedPrefix() {
        QFETCH(bool, running);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        auto put = [](const QString &path, const QByteArray &data) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath())); QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
        };
        put(volume + "/Applications/T.app/Contents/Info.plist", "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>T</string></dict></plist>");
        put(volume + "/Applications/T.app/Contents/MacOS/T", "x");
        put(volume + "/System/Library/Frameworks/F.framework/Resources/Info.plist", "<plist/>");
        put(volume + "/usr/lib/libx.dylib", "x");
        put(volume + "/usr/share/langid/langid.inv", "inv");
        put(volume + "/Library/Data/item/a.txt", "a");
        QVERIFY(QDir().mkpath(prefix));
        SafeFs::Fd held(-1);
        QString error;
        // The test's own pid is a live process that is not a darlingserver: the prefix counts as running.
        if (running) put(prefix + "/.init.pid", QByteArray::number(QCoreApplication::applicationPid()));
        else { held.fd = SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, &error); QVERIFY(held.fd >= 0); }
        const QString reason = running ? "may be running" : "holds .darling-launcher/lock";
        AppEntry entry;
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error)); QVERIFY2(error.contains(reason), qPrintable(error));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, bareRuntime(), "/usr/lib/libx.dylib", &error)); QVERIFY2(error.contains(reason), qPrintable(error));
        QStringList copied;
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error)); QVERIFY2(error.contains(reason), qPrintable(error));
        auto cli = [&](auto main, const QStringList &args) {
            QString out, err; int code; { QTextStream o(&out), e(&err); code = main(args, o, e); }
            return code == 1 && err.contains(reason);
        };
        const QStringList both{"--volume", volume, "--prefix", prefix};
        QVERIFY(cli(langidImportMain, both));
        QVERIFY(cli(frameworksImportMain, both + QStringList{"--yes"}));
        QVERIFY(cli(systemResourcesImportMain, both + QStringList{"--yes", "--path", "/Library/Data/item", "--only", "/Library/Data/item", "--list-file", temporary.path() + "/none"}));
        for (const QString &made : {"/Applications", "/usr", "/System", "/Library"}) QVERIFY2(!QFileInfo::exists(prefix + made), qPrintable(made));
    }
    void aGuestStartingDuringAnImportStopsItWithoutAPartialCopy() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        auto put = [](const QString &path, const QByteArray &data) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath())); QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
        };
        put(volume + "/Applications/T.app/Contents/Info.plist", "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>T</string></dict></plist>");
        put(volume + "/Applications/T.app/Contents/MacOS/T", "x");
        put(volume + "/Library/Data/item/a.txt", "a"); put(volume + "/Library/Data/item/b.txt", "b");
        QVERIFY(QDir().mkpath(prefix));
        // a guest that comes up after the first `quiet` checks
        const auto real = PrefixState::systemProcFs();
        const auto restore = qScopeGuard([&] { PrefixState::systemProcFs() = real; });
        int quiet = 2, checks = 0;
        PrefixState::systemProcFs().socketMayBeLive = [&](const QString &) { return ++checks > quiet; };
        AppEntry entry; QString error;
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error));
        QVERIFY2(error.contains("started in the prefix") && error.contains(prefix + "/Applications/.dlpart-"), qPrintable(error));
        QVERIFY2(error.contains("can be deleted once Darling is stopped"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/Applications/T.app"));
        const QDir applications(prefix + "/Applications");
        auto siblings = [&] { return applications.entryList({".dlpart-*"}, QDir::Dirs | QDir::Hidden); };
        const QStringList left = siblings(); QCOMPARE(left.size(), 1); // nothing is deleted under a guest
        // a destination that appears during the copy is not replaced, and this run's own sibling is removed
        checks = 0; quiet = 1000;
        std::function<void()> atRename = [&] { QVERIFY(QDir().mkpath(prefix + "/Applications/T.app")); };
        PrefixState::systemProcFs().socketMayBeLive = [&](const QString &) { if (++checks == 4 && atRename) atRename(); return checks > quiet; };
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error));
        QVERIFY(QDir(prefix + "/Applications/T.app").isEmpty()); QCOMPARE(siblings(), left);
        // a folder without write permission does not stop the cleanup
        QVERIFY(QDir().rmdir(prefix + "/Applications/T.app"));
        checks = 0; QString stuck;
        atRename = [&] {
            QVERIFY(QDir().mkpath(prefix + "/Applications/T.app"));
            for (const QString &name : siblings()) if (!left.contains(name)) stuck = applications.filePath(name);
            QVERIFY(QFile::setPermissions(stuck + "/Contents/MacOS", QFile::ReadOwner | QFile::ExeOwner));
        };
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error));
        QVERIFY(!stuck.isEmpty()); QCOMPARE(siblings(), left);
        // a cleanup that fails is reported with the path
        QVERIFY(QDir().rmdir(prefix + "/Applications/T.app"));
        checks = 0; stuck.clear();
        const auto writable = [&](bool on) {
            return QFile::setPermissions(applications.path(), QFile::ReadOwner | QFile::ExeOwner | (on ? QFile::WriteOwner : QFile::Permissions()));
        };
        const auto unlock = qScopeGuard([&] { writable(true); });
        atRename = [&] {
            QVERIFY(QDir().mkpath(prefix + "/Applications/T.app"));
            for (const QString &name : siblings()) if (!left.contains(name)) stuck = applications.filePath(name);
            QVERIFY(writable(false));
        };
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error));
        QVERIFY(!stuck.isEmpty());
        if (::geteuid() != 0) QVERIFY2(error.contains(stuck) && error.contains("can be deleted"), qPrintable(error));
        QVERIFY(writable(true));
        // leftovers neither block the next import nor show up as apps
        QVERIFY(QDir().rmdir(prefix + "/Applications/T.app"));
        atRename = nullptr; checks = 0;
        QVERIFY2(LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/T.app", &entry, &error), qPrintable(error));
        QVERIFY(siblings().contains(left.first()));
        QCOMPARE(LauncherCore::discoverApps(prefix), QStringList{"Applications/T.app"});
        put(volume + "/usr/share/langid/langid.inv", "inv");
        QStringList copied;
        checks = 0; quiet = 1;
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
        checks = 0; quiet = 1000;
        QVERIFY2(LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error), qPrintable(error));
        QCOMPARE(copied.size(), 1);
        PrefixState::systemProcFs().socketMayBeLive = [&](const QString &) { return ++checks > quiet; };
        checks = 0; quiet = 2; // the lock and the first entry, a directory
        QString out, err; int code;
        { QTextStream o(&out), e(&err); code = systemResourcesImportMain({"--volume", volume, "--prefix", prefix, "--yes", "--path", "/Library/Data/item", "--only", "/Library/Data/item", "--list-file", temporary.path() + "/none"}, o, e); }
        QCOMPARE(code, 1); QVERIFY2(err.contains("started in the prefix"), qPrintable(err));
        QVERIFY(!QFileInfo::exists(prefix + "/Library/Data/item/a.txt"));
        QVERIFY(!QFileInfo::exists(prefix + "/Library/Data/item/b.txt"));
    }
    void trashAndBrewfileStagingRefuseARunningPrefix() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString prefix = temporary.path() + "/prefix", brewfile = temporary.path() + "/Brewfile";
        QVERIFY(QDir().mkpath(prefix + "/Applications/T.app"));
        { QFile f(brewfile); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("brew \"jq\"\n"); }
        QString error;
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "T"}, {"bundle", "Applications/T.app"}, {"executable", "T"}}}}}, &error));
        LauncherCore::TrashReceipt receipt; QString guestPath, digest;
        QVERIFY2(LauncherCore::trashApp(prefix, "Applications/T.app", &error, &receipt), qPrintable(error));
        QFile pid(prefix + "/.init.pid"); QVERIFY(pid.open(QIODevice::WriteOnly)); pid.write(QByteArray::number(QCoreApplication::applicationPid())); pid.close();
        QVERIFY(!LauncherCore::restoreApp(receipt, &error)); QVERIFY2(error.contains("may be running"), qPrintable(error));
        QVERIFY(!LauncherCore::stageBrewfile(prefix, brewfile, &guestPath, &digest, &error)); QVERIFY2(error.contains("may be running"), qPrintable(error));
        QVERIFY(QDir().mkpath(prefix + "/Applications/T.app"));
        QVERIFY(LauncherCore::saveCatalog(prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"name", "T"}, {"bundle", "Applications/T.app"}, {"executable", "T"}}}}}, &error));
        QVERIFY(!LauncherCore::trashApp(prefix, "Applications/T.app", &error)); QVERIFY2(error.contains("may be running"), qPrintable(error));
        QVERIFY(QFileInfo::exists(prefix + "/Applications/T.app"));
    }
    void appsTheRuntimeShipsAreRefusedAndAMissingLauncherNamesNoRuntime() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix", install = temporary.path() + "/install", tree = install + "/libexec/darling";
        auto put = [](const QString &path, const QByteArray &data) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath())); QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
        };
        put(volume + "/Applications/T.app/Contents/Info.plist", "<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>T</string></dict></plist>");
        put(volume + "/Applications/T.app/Contents/MacOS/T", "apple");
        put(volume + "/usr/share/langid/langid.inv", "inv"); put(prefix + "/usr/share/langid/langid.inv", "inv");
        put(tree + "/Applications/T.app/Contents/MacOS/T", "darling"); put(tree + "/usr/share/langid/langid.inv", "darling");
        QVERIFY(QDir().mkpath(tree + "/System/Library")); QVERIFY(QDir().mkpath(install + "/bin"));
        AppEntry entry; QString error; QStringList copied;
        QVERIFY(!LauncherCore::importApp(volume, prefix, install, "Applications/T.app", &entry, &error));
        QVERIFY2(error.contains("already ships /Applications/T.app"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/Applications"));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, install, &copied, &error));
        QVERIFY2(error.contains("The prefix also holds " + prefix + "/usr/share/langid") && error.contains("keep it"), qPrintable(error));
        QString out, err; { QTextStream o(&out), e(&err); langidImportMain({"--volume", volume, "--prefix", prefix, "--runtime-root", install}, o, e); }
        QVERIFY2(err.contains("Darling runtime: " + tree) && !out.contains("Darling runtime"), qPrintable(out + err));
        QVERIFY(!LauncherCore::importApp(volume, prefix, volume + "/Applications", "Applications/T.app", &entry, &error)); QVERIFY2(error.contains("no System/Library"), qPrintable(error));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, volume + "/Applications", &copied, &error)); QVERIFY2(error.contains("no System/Library"), qPrintable(error));
        err.clear(); { QTextStream o(&out), e(&err); frameworksImportMain({"--volume", volume, "--prefix", prefix, "--runtime-root", volume + "/Applications", "--dry-run"}, o, e); }
        QVERIFY2(err.contains("no System/Library"), qPrintable(err));
        const QString before = QDir::currentPath(); QVERIFY(QDir::setCurrent(install + "/bin"));
        const QString guessed = LauncherCore::runtimeTree({}, temporary.path() + "/nowhere/bin/darling");
        QVERIFY(QDir::setCurrent(before));
        QCOMPARE(guessed, QString());
    }
    void theRuntimeIsNeverShadowed() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix", install = temporary.path() + "/install", tree = install + "/libexec/darling";
        auto put = [](const QString &path, const QByteArray &data) {
            QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath())); QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(data);
        };
        const QString f = "/System/Library/Frameworks/F.framework";
        put(volume + f + "/Resources/Info.plist", "apple"); put(volume + f + "/Resources/extra.txt", "apple"); put(volume + f + "/Versions/A/F", "apple");
        put(volume + "/usr/share/langid/langid.inv", "inv"); put(volume + "/usr/lib/libx.dylib", "apple");
        put(volume + "/Library/Data/item/a.txt", "apple"); put(volume + "/Library/Data/item/b.txt", "apple");
        put(tree + f + "/Resources/Info.plist", "darling"); put(tree + "/usr/share/langid/langid.inv", "darling"); put(tree + "/usr/lib/libx.dylib", "darling");
        put(tree + "/Library/Data/item/a.txt", "darling");
        QVERIFY(QDir().mkpath(prefix));
        QCOMPARE(LauncherCore::runtimeTree(install), tree);
        QCOMPARE(LauncherCore::runtimeTree(tree), tree);
        QCOMPARE(LauncherCore::runtimeTree({}, install + "/bin/darling"), QString()); // no such launcher
        QVERIFY(LauncherCore::runtimeTree(temporary.path()).isEmpty());
        QVERIFY(QFile::link("/nowhere", tree + "/Library/link"));
        QVERIFY(LauncherCore::runtimeShips(tree, "Library/link/below"));
        QVERIFY(!LauncherCore::runtimeShips(tree, "Library/Data", true));
        auto cli = [&](auto main, const QStringList &args, QString *out, QString *err) {
            QTextStream o(out), e(err); return main(args, o, e);
        };
        const QStringList both{"--volume", volume, "--prefix", prefix};
        QString out, err;
        QCOMPARE(cli(frameworksImportMain, both + QStringList{"--runtime-root", temporary.path(), "--yes"}, &out, &err), 1);
        QVERIFY2(err.contains("Cannot tell which Darling runtime"), qPrintable(err));
        QVERIFY(!QFileInfo::exists(prefix + f));
        QCOMPARE(cli(frameworksImportMain, both + QStringList{"--runtime-root", install, "--yes"}, &out, &err), 0);
        QVERIFY2(out.contains("Provided by the Darling runtime, not copied: 1"), qPrintable(out));
        QVERIFY(QFileInfo::exists(prefix + f + "/Resources/extra.txt"));
        QVERIFY(!QFileInfo::exists(prefix + f + "/Resources/Info.plist"));
        QCOMPARE(cli(systemResourcesImportMain, both + QStringList{"--runtime-root", install, "--yes", "--path", "/Library/Data/item", "--only", "/Library/Data/item", "--list-file", temporary.path() + "/none"}, &out, &err), 0);
        QVERIFY(QFileInfo::exists(prefix + "/Library/Data/item/b.txt"));
        QVERIFY(!QFileInfo::exists(prefix + "/Library/Data/item/a.txt"));
        QString error;
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, install, "/usr/lib/libx.dylib", &error)); QVERIFY2(error.contains("runtime already provides"), qPrintable(error));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, install, f + "/Versions/A/F", &error)); QVERIFY2(error.contains("whole framework is refused"), qPrintable(error));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, install, "/usr/lib/libSystem.B.dylib", &error)); QVERIFY2(error.contains("ships itself"), qPrintable(error));
        QVERIFY(!LauncherCore::importLibrary(volume, prefix, temporary.path(), "/usr/lib/libx.dylib", &error)); QVERIFY2(error.contains("Not a Darling runtime"), qPrintable(error));
        QStringList copied;
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, tree, &copied, &error)); QVERIFY2(error.contains("already provides /usr/share/langid"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/usr"));
        QVERIFY(!QFileInfo::exists(prefix + f + "/Versions/A/F"));
    }
    void langidImportCli() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(volume + "/usr/share/langid")); QVERIFY(QDir().mkpath(prefix));
        QFile data(volume + "/usr/share/langid/langid.inv"); QVERIFY(data.open(QIODevice::WriteOnly)); QVERIFY(data.write("inv") == 3); data.close();
        auto run = [&](const QStringList &args, QString *outText, QString *errText) {
            QString o, e; int code; { QTextStream out(&o), err(&e); code = langidImportMain(args, out, err); }
            *outText = o.trimmed(); *errText = e.trimmed(); return code;
        };
        QString out, err;
        QCOMPARE(run({"--volume", volume}, &out, &err), 2);
        QCOMPARE(run({"--volume", volume, "--prefix", prefix, "--volume", volume}, &out, &err), 2);
        QCOMPARE(run({"--volume", volume, "--prefix", prefix}, &out, &err), 0); QCOMPARE(out, QString("imported 1 files"));
        QFile imported(prefix + "/usr/share/langid/langid.inv"); QVERIFY(imported.open(QIODevice::ReadOnly)); QCOMPARE(imported.readAll(), QByteArray("inv"));
        QCOMPARE(run({"--volume", volume, "--prefix", prefix}, &out, &err), 0); QCOMPARE(out, QString("already present"));
        QVERIFY(QDir(volume + "/usr/share/langid").removeRecursively());
        QVERIFY(QDir(prefix + "/usr/share/langid").removeRecursively());
        QCOMPARE(run({"--volume", volume, "--prefix", prefix}, &out, &err), 1); QVERIFY2(err.contains("no /usr/share/langid"), qPrintable(err));
    }
    void langidImport() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix", langid = volume + "/usr/share/langid";
        QVERIFY(QDir().mkpath(volume + "/usr/share")); QVERIFY(QDir().mkpath(prefix));
        QStringList copied; QString error;
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY2(error.contains("no /usr/share/langid"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
        QVERIFY(QDir().mkpath(langid + "/sub"));
        auto write = [](const QString &path, const QByteArray &data) { QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(data) == data.size(); };
        QVERIFY(write(langid + "/langid.inv", "inv")); QVERIFY(write(langid + "/langid_base.inv", "base")); QVERIFY(write(langid + "/sub/extra.bin", "extra"));
        QVERIFY2(LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error), qPrintable(error));
        copied.sort(); QCOMPARE(copied, (QStringList{"langid.inv", "langid_base.inv", "sub/extra.bin"}));
        QFile imported(prefix + "/usr/share/langid/langid_base.inv"); QVERIFY(imported.open(QIODevice::ReadOnly)); QCOMPARE(imported.readAll(), QByteArray("base"));
        QVERIFY(QFileInfo::exists(langid + "/langid.inv"));
        QVERIFY2(LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error), qPrintable(error));
        QVERIFY(copied.isEmpty());
        QVERIFY(write(prefix + "/usr/share/langid/langid.inv", "locally changed"));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY2(error.contains("different"), qPrintable(error));
        QCOMPARE(QFileInfo(prefix + "/usr/share/langid/langid.inv").size(), qint64(15));
        QVERIFY(QDir(prefix + "/usr/share/langid").removeRecursively());
        QVERIFY(QDir().mkpath(temporary.path() + "/outside")); QVERIFY(write(temporary.path() + "/outside/secret", "private"));
        QVERIFY(QFile::link(temporary.path() + "/outside/secret", langid + "/escape"));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY2(error.contains("Symlink leaves"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
        QVERIFY(QFile::remove(langid + "/escape"));
        QVERIFY(QDir(volume + "/usr/share/langid").removeRecursively());
        QVERIFY(QFile::link(temporary.path() + "/outside", langid));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY2(error.contains("outside the selected volume"), qPrintable(error));
        QVERIFY(QFile::remove(langid)); QVERIFY(QDir().mkpath(langid)); QVERIFY(write(langid + "/langid.inv", "inv"));
        QVERIFY(QDir(prefix + "/usr").removeRecursively());
        QVERIFY(QFile::link(temporary.path() + "/outside", prefix + "/usr"));
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY(!QFileInfo::exists(temporary.path() + "/outside/share"));
        QVERIFY(QFile::remove(prefix + "/usr"));
        QVERIFY2(::mkfifo(qPrintable(langid + "/pipe"), 0600) == 0, "mkfifo failed");
        QElapsedTimer timer; timer.start();
        QVERIFY(!LauncherCore::importLangidData(volume, prefix, bareRuntime(), &copied, &error));
        QVERIFY2(error.contains("Not a regular file"), qPrintable(error));
        QVERIFY(timer.elapsed() < 5000); QVERIFY(!QFileInfo::exists(prefix + "/usr/share/langid"));
    }
    void catalogBrewfileAndIssue() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString prefix = temporary.path() + "/prefix"; QVERIFY(QDir().mkpath(prefix));
        QJsonObject catalog{{"apps", QJsonArray{QJsonObject{{"name", "Test"}}}}}; QString error;
        QVERIFY2(LauncherCore::saveCatalog(prefix, catalog, &error), qPrintable(error));
        QCOMPARE(LauncherCore::loadCatalog(prefix), catalog);
        QString source = temporary.path() + "/Brewfile"; QFile file(source); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("brew \"wget\"\n"); file.close();
        QString guest, digest;
        QVERIFY2(LauncherCore::stageBrewfile(prefix, source, &guest, &digest, &error), qPrintable(error));
        QCOMPARE(guest, "/.darling-launcher/Brewfile");
        QCOMPARE(digest, QString::fromLatin1(QCryptographicHash::hash("brew \"wget\"\n", QCryptographicHash::Sha256).toHex()));
        QFile staged(prefix + guest); QVERIFY(staged.open(QIODevice::ReadOnly)); QCOMPARE(staged.readAll(), QByteArray("brew \"wget\"\n")); staged.close();
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate)); file.write("mas(\"App\", id: 123)\n"); file.close();
        QVERIFY(!LauncherCore::stageBrewfile(prefix, source, &guest, &digest, &error));
        AppEntry entry{"Test", "Applications/Test.app", "Test", "System/Applications/Test.app"};
        QString issue = LauncherCore::issueDraft(entry, QJsonArray{QJsonObject{{"symbol", "_Example"}, {"library", "/usr/lib/libExample.dylib"}, {"action", "imported"}}},
            "Symbol not found: _Example", "/mnt/mac", prefix, "/usr/bin/darling");
        QVERIFY(issue.contains("/mnt/mac/System/Applications/Test.app"));
        QVERIFY(issue.contains("_Example expected in /usr/lib/libExample.dylib"));
        QVERIFY(issue.contains("No binary implementation was inspected"));
    }
    void appDiscoveryAndImport() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        QString app = volume + "/System/Applications/Utilities/Test.app";
        QVERIFY(QDir().mkpath(app + "/Contents/MacOS")); QVERIFY(QDir().mkpath(prefix));
        QFile plist(app + "/Contents/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly));
        plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Test</string></dict></plist>"); plist.close();
        QFile binary(app + "/Contents/MacOS/Test"); QVERIFY(binary.open(QIODevice::WriteOnly)); binary.write("fixture"); binary.close();
        QVERIFY(QDir().mkpath(app + "/Contents/Helpers/Internal.app"));
        QVERIFY(QDir().mkpath(temporary.path() + "/outside/Escaped.app"));
        QVERIFY(QFile::link(temporary.path() + "/outside", volume + "/System/Applications/Escape"));
        QCOMPARE(LauncherCore::discoverApps(volume), QStringList{"System/Applications/Utilities/Test.app"});
        AppEntry entry; QString error;
        QVERIFY2(LauncherCore::importApp(volume, prefix, bareRuntime(), "System/Applications/Utilities/Test.app", &entry, &error), qPrintable(error));
        QCOMPARE(entry.executable, "Test");
        QCOMPARE(entry.sourceRelative, "System/Applications/Utilities/Test.app");
        QVERIFY(QFileInfo::exists(prefix + "/Applications/Test.app/Contents/MacOS/Test"));
    }
    void aBundleOfAnotherFolderInstallsUnderTheRulesOfImport() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString folder = temporary.path() + "/staging", prefix = temporary.path() + "/prefix", runtime = temporary.path() + "/runtime";
        QVERIFY(QDir().mkpath(folder + "/Payload/Flat.app")); QVERIFY(QDir().mkpath(prefix)); QVERIFY(QDir().mkpath(runtime + "/System/Library"));
        QFile plist(folder + "/Payload/Flat.app/Info.plist"); QVERIFY(plist.open(QIODevice::WriteOnly));
        plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleDisplayName</key><string>Flat Name</string><key>CFBundleIconFile</key><string>Icon</string><key>CFBundleExecutable</key><string>../x</string></dict></plist>"); plist.close();
        QFile icon(folder + "/Payload/Flat.app/Icon.png"); QVERIFY(icon.open(QIODevice::WriteOnly)); icon.close();
        const auto preview = LauncherCore::appPreview(folder, "Payload/Flat.app");
        QCOMPARE(preview.name, "Flat Name"); QCOMPARE(preview.iconPath, icon.fileName());
        QVERIFY(LauncherCore::declaredExecutable(plist.fileName()).isEmpty()); // leaves the bundle
        QString installed, error;
        QVERIFY2(LauncherCore::installBundle(folder, prefix, runtime, "Payload/Flat.app", &installed, &error), qPrintable(error));
        QCOMPARE(installed, "Applications/Flat.app"); QVERIFY(QFileInfo::exists(prefix + "/Applications/Flat.app/Info.plist"));
        QVERIFY(!LauncherCore::installBundle(folder, prefix, runtime, "Payload/Flat.app", &installed, &error));
        QVERIFY2(error.contains("already exists"), qPrintable(error));
        QVERIFY(QDir(prefix + "/Applications").removeRecursively()); QVERIFY(QDir().mkpath(runtime + "/Applications/Flat.app"));
        QVERIFY(!LauncherCore::installBundle(folder, prefix, runtime, "Payload/Flat.app", &installed, &error));
        QVERIFY2(error.contains("already ships"), qPrintable(error)); QVERIFY(!QFileInfo::exists(prefix + "/Applications"));
    }
    void aBundleIsRecordedUnderTheLockBeforeItGetsItsName() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString folder = temporary.path() + "/staging", prefix = temporary.path() + "/prefix";
        const QString applications = prefix + "/Applications", outside = temporary.path() + "/outside";
        QVERIFY(QDir().mkpath(folder + "/Payload/A.app"));
        QVERIFY(QDir().mkpath(prefix));
        QString error;
        const auto install = [&](const std::function<bool(QString *)> &record) {
            return LauncherCore::installBundle(folder, prefix, bareRuntime(), "Payload/A.app", nullptr, &error, {}, record);
        };
        const auto entries = [&] { return QDir(applications).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot); };
        bool locked = false, early = false;
        QVERIFY(!install([&](QString *why) {
            const SafeFs::Fd second(SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, why));
            locked = second.fd < 0;
            early = !QFileInfo::exists(applications + "/A.app");
            return LauncherCore::fail(why, "no record");
        }));
        QVERIFY(locked);
        QVERIFY(early);
        QCOMPARE(error, QString("no record"));
        QCOMPARE(entries(), QStringList());
        // The folder is swapped for a link: the copy is not deleted by path, and the message says that it is there.
        QString victim;
        QVERIFY(!install([&](QString *why) {
            victim = outside + '/' + entries().value(0) + "/keep";
            QDir().mkpath(QFileInfo(victim).path());
            QFile file(victim);
            [[maybe_unused]] const bool made = file.open(QIODevice::WriteOnly);
            QDir().rename(applications, applications + ".moved");
            QFile::link(outside, applications);
            return LauncherCore::fail(why, "no record");
        }));
        QVERIFY(QFileInfo::exists(victim));
        QVERIFY2(error.contains("is left at"), qPrintable(error));
    }
    void aCancelledCopyLeavesNothing() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString folder = temporary.path() + "/staging", prefix = temporary.path() + "/prefix";
        QVERIFY(QDir().mkpath(folder + "/Payload/A.app"));
        QVERIFY(QDir().mkpath(prefix));
        QFile file(folder + "/Payload/A.app/x");
        QVERIFY(file.open(QIODevice::WriteOnly));
        QString error;
        QVERIFY(!LauncherCore::installBundle(folder, prefix, bareRuntime(), "Payload/A.app", nullptr, &error, [] { return true; }));
        QCOMPARE(QDir(prefix + "/Applications").entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList());
    }
    void aCatalogThatCannotBeReadIsNeverReplaced() {
        QTemporaryDir prefix; QVERIFY(prefix.isValid());
        const QString path = LauncherCore::catalogPath(prefix.path());
        QString error;
        const auto record = [](const QString &name) { return QJsonObject{{"bundle", "Applications/A.app"}, {"name", name}}; };
        QVERIFY(LauncherCore::recordApps(prefix.path(), {record("old")}, &error));
        QVERIFY(LauncherCore::recordApps(prefix.path(), {record("new")}, &error));
        QCOMPARE(LauncherCore::loadCatalog(prefix.path()).value("apps").toArray(), QJsonArray{record("new")});
        for (const QByteArray &text : {QByteArray("{broken"), QByteArray("[]"), QByteArray("{\"apps\": {}}")}) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(text);
            file.close();
            QVERIFY(!LauncherCore::recordApps(prefix.path(), {record("x")}, &error));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), text);
        }
    }
    void trashDropsTheRecordOfAnAppThatIsNotThere() {
        QTemporaryDir prefix; QVERIFY(prefix.isValid());
        QVERIFY(QDir().mkpath(prefix.path() + "/Applications"));
        QVERIFY(QFile::link(prefix.path() + "/nowhere", prefix.path() + "/Applications/Dangling.app"));
        const auto record = [](const QString &name) { return QJsonObject{{"bundle", "Applications/" + name + ".app"}}; };
        const QJsonArray kept{record("Dangling")};
        const QJsonObject catalog{{"apps", QJsonArray{record("Gone"), record("Dangling"), record("Gone")}}};
        QString error;
        QVERIFY(LauncherCore::saveCatalog(prefix.path(), catalog, &error));
        LauncherCore::TrashReceipt receipt;
        {
            const SafeFs::Fd held(SafeFs::lockFile(prefix.path(), ".darling-launcher/lock", 0755, &error));
            QVERIFY(!LauncherCore::trashApp(prefix.path(), "Applications/Gone.app", &error, &receipt));
        }
        QVERIFY(!LauncherCore::trashApp(prefix.path(), "Applications/Dangling.app", &error, &receipt));
        QCOMPARE(LauncherCore::loadCatalog(prefix.path()), catalog);
        QVERIFY2(LauncherCore::trashApp(prefix.path(), "Applications/Gone.app", &error, &receipt), qPrintable(error));
        QCOMPARE(LauncherCore::loadCatalog(prefix.path()).value("apps").toArray(), kept);
        QVERIFY(receipt.trashedPath.isEmpty());
        QVERIFY(!LauncherCore::restoreApp(receipt, &error));
        QVERIFY(!QFileInfo::exists(prefix.path() + "/.darling-launcher/trash"));
    }
    void aDamagedCatalogStopsAnImportBeforeTheCopy() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", prefix = temporary.path() + "/prefix";
        const QString app = volume + "/Applications/Test.app";
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        QVERIFY(QDir().mkpath(app + "/Contents/MacOS"));
        QVERIFY(QDir().mkpath(prefix + "/.darling-launcher"));
        QFile plist(app + "/Contents/Info.plist");
        QVERIFY(plist.open(QIODevice::WriteOnly));
        plist.write("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Test</string></dict></plist>");
        plist.close();
        QFile binary(app + "/Contents/MacOS/Test");
        QVERIFY(binary.open(QIODevice::WriteOnly));
        QFile catalog(LauncherCore::catalogPath(prefix));
        QVERIFY(catalog.open(QIODevice::WriteOnly));
        catalog.write("{broken");
        catalog.close();
        AppEntry entry;
        QString error;
        QVERIFY(!LauncherCore::importApp(volume, prefix, bareRuntime(), "Applications/Test.app", &entry, &error));
        QVERIFY2(error.contains("catalog cannot be read"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(prefix + "/Applications"));
    }
    void aStartIsRefusedForABlockedBundle() {
        QTemporaryDir prefix; QVERIFY(prefix.isValid());
        const QString bundle = "Applications/A.app";
        QString error;
        QVERIFY(LauncherCore::startRefusal(prefix.path(), bundle).isEmpty());
        const QJsonObject free{{"bundle", bundle}}, blocked{{"bundle", bundle}, {"blocked", "why not"}};
        QVERIFY(LauncherCore::saveCatalog(prefix.path(), QJsonObject{{"apps", QJsonArray{free, blocked}}}, &error));
        QCOMPARE(LauncherCore::startRefusal(prefix.path(), bundle), QString("why not"));
        QVERIFY(LauncherCore::startRefusal(prefix.path(), "Applications/B.app").isEmpty());
        QFile file(LauncherCore::catalogPath(prefix.path()));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{broken");
        file.close();
        QVERIFY(LauncherCore::startRefusal(prefix.path(), bundle).contains("cannot be read"));
    }
    void checkedAppDiscovery() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume";
        const QString apps = volume + "/System/Applications";
        const QString outside = temporary.path() + "/outside";
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        QVERIFY(QDir().mkpath(apps + "/Utilities/Zeta.app"));
        QVERIFY(QDir().mkpath(apps + "/Alpha.app"));
        QVERIFY(QDir().mkpath(apps + "/Café.app"));
        QVERIFY(QDir().mkpath(apps + "/.Hidden.app"));
        QVERIFY(QDir().mkpath(apps + "/.HiddenParent/Invisible.app"));
        QVERIFY(QDir().mkpath(outside + "/Escaped.app"));
        QVERIFY(QFile::link(outside, apps + "/External"));
        QStringList found; QString error;
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Success);
        QCOMPARE(found, QStringList({"System/Applications/Alpha.app", "System/Applications/Café.app", "System/Applications/Utilities/Zeta.app"}));
        QCOMPARE(LauncherCore::discoverApps(volume), found);

        QVERIFY(QDir(apps).removeRecursively());
        QVERIFY(QDir().mkpath(volume + "/Applications"));
        found << "stale";
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Success);
        QVERIFY(found.isEmpty());
        QVERIFY(error.isEmpty());
        QCOMPARE(LauncherCore::discoverApps(volume), found);

        found << "stale";
        QCOMPARE(LauncherCore::listAppsChecked(temporary.path() + "/missing", &found, &error), LauncherCore::AppDiscoveryStatus::InvalidInput);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());

        QVERIFY(QDir().mkpath(temporary.path() + "/invalid"));
        QCOMPARE(LauncherCore::listAppsChecked(temporary.path() + "/invalid", &found, &error), LauncherCore::AppDiscoveryStatus::InvalidInput);
        QVERIFY(found.isEmpty()); QVERIFY(!error.isEmpty());

        QVERIFY(QDir().mkpath(volume + "/Applications/Good.app"));
        QVERIFY(QDir(apps).removeRecursively());
        QVERIFY(QFile::link(outside, apps));
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::InvalidInput);
        QVERIFY(found.isEmpty());
        QCOMPARE(LauncherCore::discoverApps(volume), QStringList{"Applications/Good.app"});
    }
    void checkedAppDiscoveryRefusesSymlinkedLayout_data() {
        QTest::addColumn<QString>("linked");
        for (const auto &path : {"System", "System/Library"}) QTest::newRow(path) << QString(path);
    }
    void checkedAppDiscoveryRefusesSymlinkedLayout() {
        QFETCH(QString, linked);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume", moved = temporary.path() + "/outside";
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        QVERIFY(QDir().mkpath(volume + "/Applications/Alpha.app"));
        QVERIFY(QDir().rename(volume + '/' + linked, moved));
        QVERIFY(QFile::link(moved, volume + '/' + linked));
        QStringList found{"stale"}; QString error;
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::InvalidInput);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void checkedAppDiscoveryUnreadableNestedDirectory() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume";
        const QString nested = volume + "/Applications/Restricted";
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        QVERIFY(QDir().mkpath(volume + "/Applications/Alpha.app"));
        QVERIFY(QDir().mkpath(nested + "/Hidden.app"));
        QVERIFY(QDir().mkpath(volume + "/System/Applications"));
        QStringList found{"stale"}; QString error;
        QVERIFY(QFile::setPermissions(nested, QFileDevice::Permissions{}));
        const auto restorePermissions = qScopeGuard([&] { QFile::setPermissions(nested, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner); });
        if (::faccessat(AT_FDCWD, QFile::encodeName(nested).constData(), R_OK | X_OK, AT_EACCESS) == 0)
            QSKIP("Effective user permissions still allow reading and traversing the nested directory");
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Unavailable);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void checkedAppDiscoveryUnreadableLayoutAncestor() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume";
        const QString system = volume + "/System";
        QVERIFY(QDir().mkpath(volume + "/Applications/Alpha.app"));
        QVERIFY(QDir().mkpath(system + "/Applications/Hidden.app"));
        QVERIFY(QDir().mkpath(system + "/Library"));
        QVERIFY(QFile::setPermissions(system, QFileDevice::Permissions{}));
        const auto restorePermissions = qScopeGuard([&] { QFile::setPermissions(system, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner); });
        if (::faccessat(AT_FDCWD, QFile::encodeName(system).constData(), X_OK, AT_EACCESS) == 0)
            QSKIP("Effective user permissions still allow access to the required layout ancestor");
        QStringList found{"stale"}; QString error;
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Unavailable);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void checkedAppDiscoveryUnrepresentableFilename() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume";
        const QString apps = volume + "/Applications";
        QVERIFY(QDir().mkpath(apps + "/Alpha.app"));
        QVERIFY(QDir().mkpath(volume + "/System/Applications"));
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        const QByteArray appsPath = QFile::encodeName(apps);
        const int appsFd = ::open(appsPath.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        QVERIFY(appsFd >= 0);
        const auto closeAppsFd = qScopeGuard([&] { ::close(appsFd); });
        const QByteArray rawName("Invalid\xff.app", 12);
        QVERIFY(::mkdirat(appsFd, rawName.constData(), 0700) == 0);
        const auto removeFixtureName = qScopeGuard([&] { ::unlinkat(appsFd, rawName.constData(), AT_REMOVEDIR); });
        QStringList found{"stale"}; QString error;
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Unavailable);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void checkedAppDiscoveryDepthLimit() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString volume = temporary.path() + "/volume";
        QVERIFY(QDir().mkpath(volume + "/System/Library"));
        QString chain = "Applications";
        for (int i = 0; i < 64; ++i) chain += "/d" + QString::number(i);
        QVERIFY(QDir().mkpath(volume + '/' + chain + "/Boundary.app"));
        QStringList found; QString error;
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Success);
        QCOMPARE(found, QStringList{chain + "/Boundary.app"});
        QVERIFY(QDir().mkpath(volume + '/' + chain + "/d64/TooDeep.app"));
        found << "stale";
        QCOMPARE(LauncherCore::listAppsChecked(volume, &found, &error), LauncherCore::AppDiscoveryStatus::Unavailable);
        QVERIFY(found.isEmpty());
        QVERIFY(!error.isEmpty());
    }
};
QTEST_GUILESS_MAIN(CoreTest)
#include "core_test.moc"
