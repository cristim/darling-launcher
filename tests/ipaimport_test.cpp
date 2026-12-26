// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic .ipa and .pkg files only.
#include "core.h"
#include "ipaimport.h"
#include "store_fixture.h"
#include "safefs.h"
#include <QDir>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>

static void write(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(data);
}

struct Case {
    QTemporaryDir dir;
    QString prefix = dir.path() + "/prefix";
    IpaImport::Options options{dir.path() + "/a.ipa", prefix, dir.path() + "/runtime",
                               [](const QString &, qint64) { return QString(); }}; // whatever this disk has free
    Case() {
        QDir().mkpath(prefix);
        QDir().mkpath(options.runtimeTree + "/System/Library");
    }
    void ipa(const QByteArray &executable, const QString &declared = "App", const QString &app = "A.app") {
        const QString tree = dir.path() + "/zip", bundle = tree + "/Payload/" + app;
        QDir(tree).removeRecursively();
        write(bundle + "/Info.plist", "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleName</key><string>Name</string>"
                                      "<key>CFBundleExecutable</key><string>" + declared.toUtf8() + "</string></dict></plist>");
        write(bundle + "/App", executable);
        write(tree + "/iTunesMetadata.plist", "someone@example.invalid");
        QProcess zip;
        zip.setWorkingDirectory(tree);
        zip.start("/usr/bin/python3", {"-I", "-m", "zipfile", "-c", options.ipa, "Payload", "iTunesMetadata.plist"});
        QVERIFY(zip.waitForFinished() && zip.exitCode() == 0);
    }
    void pkg(const QByteArray &executable) {
        const QString tree = dir.path() + "/root", contents = tree + "/A.app/Contents";
        write(contents + "/Info.plist", "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleName</key><string>Name</string>"
                                        "<key>CFBundleExecutable</key><string>App</string></dict></plist>");
        write(contents + "/MacOS/App", executable);
        options.kind = StoreSearch::Kind::Mac;
        QVERIFY(makePkg(tree, options.ipa));
    }
    QString run() {
        IpaImport::Importer importer(options);
        QSignalSpy finished(&importer, &IpaImport::Importer::finished);
        importer.start();
        if (!finished.isEmpty()) return "finished before start() returned";
        return finished.wait(20000) ? finished.first().first().toString() : "no result";
    }
    QStringList staging() const { return QDir(dir.path()).entryList({".ipaimport-*"}, QDir::Dirs | QDir::Hidden); }
};

class IpaImportTest : public QObject {
    Q_OBJECT
private slots:
    void installsAndBlocks_data() {
        QTest::addColumn<QByteArray>("executable"); QTest::addColumn<QString>("reason");
        QTest::newRow("encrypted") << image(1) << "protected by FairPlay (";
        QTest::newRow("not encrypted") << image(0) << "not supported yet";
        QTest::newRow("unknown") << QByteArray("text") << "could not be checked";
        QTest::newRow("empty") << QByteArray() << "could not be checked";
    }
    void installsAndBlocks() {
        QFETCH(QByteArray, executable); QFETCH(QString, reason);
        Case c; c.ipa(executable);
        qint64 needed = 0;
        QFile::Permissions staging;
        c.options.diskCheck = [&](const QString &, qint64 bytes) {
            needed = bytes;
            staging = QFileInfo(c.dir.path() + '/' + c.staging().value(0)).permissions();
            return QString();
        };
        QCOMPARE(c.run(), QString());
        QVERIFY(needed > 2 * executable.size());
        QVERIFY((staging & QFile::ExeOwner) && !(staging & (QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther)));
        QVERIFY(!QFileInfo::exists(c.options.ipa));
        QCOMPARE(c.staging(), QStringList());
        QVERIFY(QFileInfo::exists(c.prefix + "/Applications/A.app/App"));
        const auto record = LauncherCore::loadCatalog(c.prefix).value("apps").toArray().first().toObject();
        QCOMPARE(record.value("name").toString(), QString("Name"));
        QCOMPARE(record.value("bundle").toString(), QString("Applications/A.app"));
        QCOMPARE(record.value("executable").toString(), QString("App"));
        QCOMPARE(record.value("origin").toString(), QString("app-store"));
        QVERIFY2(record.value("blocked").toString().contains(reason), qPrintable(record.value("blocked").toString()));
    }
    void macAppsAreBlockedOnlyWhenTheyCannotRun_data() {
        QTest::addColumn<QByteArray>("executable"); QTest::addColumn<QString>("reason");
        QByteArray i386 = thinWith(3, {}, 7);
        patch32(i386, 0, 0xfeedface);
        // x86_64 code runs on both hosts, so these rows do not depend on the one the test is built for.
        QTest::newRow("not encrypted") << image(0, 0x01000007) << "";
        QTest::newRow("encrypted") << image(1, 0x01000007) << "protected by FairPlay (";
        const auto built = [](quint32 platform) { return thinWith(3, {buildVersionCmd(platform)}, 0x01000007); };
        QTest::newRow("Catalyst") << built(6) << "";
        QTest::newRow("iOS program") << built(2) << "made for iPhone or iPad";
        QTest::newRow("watch program") << built(4) << "It is not made for the Mac";
        QTest::newRow("encrypted iOS program") << thinWith(3, {buildVersionCmd(2), cryptCmd(1)}, 0x01000007) << "protected by FairPlay (";
        QTest::newRow("unknown") << QByteArray("text") << "could not be checked";
        QTest::newRow("no code for this processor") << i386 << "no code for this computer's processor";
    }
    void macAppsAreBlockedOnlyWhenTheyCannotRun() {
        QFETCH(QByteArray, executable); QFETCH(QString, reason);
        Case c; c.pkg(executable);
        QCOMPARE(c.run(), QString());
        QVERIFY(!QFileInfo::exists(c.options.ipa));
        QCOMPARE(c.staging(), QStringList());
        QVERIFY(QFileInfo::exists(c.prefix + "/Applications/A.app/Contents/MacOS/App"));
        const auto record = LauncherCore::loadCatalog(c.prefix).value("apps").toArray().first().toObject();
        QCOMPARE(record.value("name").toString(), QString("Name"));
        QCOMPARE(record.value("executable").toString(), QString("App"));
        QCOMPARE(record.value("origin").toString(), QString("app-store"));
        QCOMPARE(record.contains("blocked"), !reason.isEmpty());
        QVERIFY2(record.value("blocked").toString().contains(reason), qPrintable(record.value("blocked").toString()));
    }
    void refusalsAndCancelLeaveNothing_data() {
        QTest::addColumn<QString>("how"); QTest::addColumn<QString>("expected");
        QTest::newRow("disk") << "disk" << "no room";
        QTest::newRow("cancel") << "cancel" << "cancelled";
        QTest::newRow("damaged") << "damaged" << "damaged";
        QTest::newRow("executable leaves the bundle") << "../x" << "CFBundleExecutable";
        QTest::newRow("executable missing") << "Gone" << "executable is missing";
        QTest::newRow("huge Info.plist") << "huge" << "too large";
        QTest::newRow("catalog") << "catalog" << "catalog cannot be read";
        QTest::newRow("record") << "record" << "ermission";
        QTest::newRow("catalog broken after unpacking") << "late" << "catalog cannot be read";
        QTest::newRow("cancel before the copy") << "copy" << "cancelled";
        QTest::newRow("prefix in use") << "locked" << "holds";
        QTest::newRow("already there") << "exists" << "already exists";
        QTest::newRow("shipped") << "shipped" << "already ships";
        QTest::newRow(".ipa cannot be deleted") << "kept" << "Cannot delete";
        QTest::newRow("mount point") << "mount" << "filesystem of its own";
    }
    void refusalsAndCancelLeaveNothing() {
        QFETCH(QString, how); QFETCH(QString, expected);
        QString declared = how == "Gone" || how == "../x" ? how : QString("App");
        if (how == "huge") declared += "</string><key>Pad</key><string>" + QString(9 << 20, 'a');
        Case c; c.ipa(image(0), declared);
        if (how == "damaged") write(c.options.ipa, "not a zip");
        if (how == "mount") c.options.prefix = "/dev/shm";
        if (how == "catalog") write(LauncherCore::catalogPath(c.prefix), "{broken");
        if (how == "record") { write(c.prefix + "/.darling-launcher/lock", ""); QVERIFY(::chmod(QFile::encodeName(c.prefix + "/.darling-launcher").constData(), 0500) == 0); }
        if (how == "exists") QDir().mkpath(c.prefix + "/Applications/A.app");
        if (how == "shipped") QDir().mkpath(c.options.runtimeTree + "/Applications/A.app");
        if (how == "kept") {
            QDir().mkpath(c.dir.path() + "/readonly");
            QVERIFY(QFile::rename(c.options.ipa, c.dir.path() + "/readonly/a.ipa"));
            c.options.ipa = c.dir.path() + "/readonly/a.ipa";
            QVERIFY(::chmod(QFile::encodeName(c.dir.path() + "/readonly").constData(), 0500) == 0);
        }
        QString error;
        const SafeFs::Fd held(how == "locked" ? SafeFs::lockFile(c.prefix, ".darling-launcher/lock", 0755, &error) : -1);
        IpaImport::Importer *running = nullptr;
        bool unpacking = false;
        c.options.unpacked = [&] {
            if (how == "late") write(LauncherCore::catalogPath(c.prefix), "{broken");
            if (how == "copy") running->cancel();
        };
        c.options.diskCheck = [&](const QString &, qint64) {
            unpacking = true;
            if (how == "cancel") running->cancel();
            return how == "disk" ? QString("no room") : QString();
        };
        IpaImport::Importer importer(c.options);
        running = &importer;
        QSignalSpy finished(&importer, &IpaImport::Importer::finished);
        importer.start();
        QVERIFY(finished.wait(20000));
        ::chmod(QFile::encodeName(c.prefix + "/.darling-launcher").constData(), 0700);
        error = finished.first().first().toString();
        QVERIFY2(error.contains(expected), qPrintable(error));
        ::chmod(QFile::encodeName(c.dir.path() + "/readonly").constData(), 0700);
        QCOMPARE(QFileInfo::exists(c.options.ipa), how == "kept");
        // What can be told from the name is refused before anything is unpacked.
        if (how == "locked" || how == "exists" || how == "shipped" || how == "catalog") QVERIFY(!unpacking);
        if (how == "late") {
            QFile catalog(LauncherCore::catalogPath(c.prefix));
            QVERIFY(catalog.open(QIODevice::ReadOnly));
            QCOMPARE(catalog.readAll(), QByteArray("{broken"));
        }
        QCOMPARE(QDir(c.prefix + "/Applications").entryList({".dlpart-*"}, QDir::Dirs | QDir::Hidden), QStringList());
        QCOMPARE(c.staging(), QStringList());
        QCOMPARE(QFileInfo::exists(c.prefix + "/Applications/A.app"), how == "exists");
    }
    void anOlderRecordOfTheBundleIsReplaced() {
        Case c; c.ipa(image(0));
        QString error;
        QVERIFY(LauncherCore::saveCatalog(c.prefix, QJsonObject{{"apps", QJsonArray{QJsonObject{{"bundle", "Applications/A.app"}}}}}, &error));
        QCOMPARE(c.run(), QString());
        QCOMPARE(LauncherCore::loadCatalog(c.prefix).value("apps").toArray().size(), 1);
    }
    void oldLeftoversGoAtTheNextStart() {
        Case c; c.ipa(image(0));
        const QString old = c.dir.path() + "/.ipaimport-old", young = c.dir.path() + "/.ipaimport-young";
        write(old + "/out/f", "x"); write(young + "/f", "x");
        const timespec then[2] = {{::time(nullptr) - 90000, 0}, {::time(nullptr) - 90000, 0}};
        QVERIFY(::utimensat(AT_FDCWD, QFile::encodeName(old).constData(), then, 0) == 0);
        QCOMPARE(c.run(), QString());
        QCOMPARE(c.staging(), QStringList{".ipaimport-young"});
    }
};
QTEST_GUILESS_MAIN(IpaImportTest)
#include "ipaimport_test.moc"
