// SPDX-License-Identifier: GPL-3.0-or-later
#include "manifest.h"
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

using Manifest::Entry;

namespace {
QByteArray native(const QString &path) { return QFile::encodeName(path); }
bool put(const QString &path, const QByteArray &data) {
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}
QByteArray slurp(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }
QByteArray sha(const QByteArray &data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex(); }
struct Scan {
    bool ok = false;
    QString error;
    QVector<Manifest::Problem> problems;
    QMap<QByteArray, Entry> entries;
    Scan(const QString &root, const Manifest::ScanOptions &options = {}) {
        ok = Manifest::scan(root, options, [this](const Entry &e) { entries.insert(e.path, e); return true; }, &problems, &error);
    }
};
auto produce(const QVector<Entry> &entries) {
    return [entries](const Manifest::Sink &sink) {
        for (const Entry &e : entries)
            if (!sink(e)) return false;
        return true;
    };
}
auto scanned(const QString &root, const Manifest::ScanOptions &options, QString *error) {
    return [root, options, error](const Manifest::Sink &sink) {
        QVector<Manifest::Problem> problems;
        return Manifest::scan(root, options, sink, &problems, error);
    };
}
bool ignore(const Entry &) { return true; }
Entry fileEntry(const QByteArray &path) {
    Entry e;
    e.path = path; e.mode = S_IFREG | 0644;
    return e;
}
// Body lines plus a trailer that matches them, so only the rule under test can reject the file.
QByteArray sealed(const QByteArray &body, int count) {
    return body + QJsonDocument(QJsonObject{{"entries", count}, {"sha256", QString(sha(body))}}).toJson(QJsonDocument::Compact) + '\n';
}
qint64 memoryKiB(const char *key) {
    const QByteArray status = slurp("/proc/self/status");
    const int at = status.indexOf(key);
    return at < 0 ? -1 : status.mid(at + int(qstrlen(key)), 16).simplified().split(' ').first().toLongLong();
}
}

class ManifestTest : public QObject {
    Q_OBJECT
    QScopedPointer<QTemporaryDir> dir;
    QString root, out;
    bool loads(const QByteArray &bytes, QString *error) {
        return put(out + "/m", bytes) && Manifest::load(out, "m", ignore, error);
    }
private slots:
    void init() {
        dir.reset(new QTemporaryDir);
        root = dir->filePath("root"); out = dir->filePath("out");
        QVERIFY(QDir().mkpath(root) && QDir().mkpath(out));
    }

    void recordsTypesAndFields() {
        QVERIFY(QDir().mkpath(root + "/d") && put(root + "/d/f", "hello"));
        QVERIFY(::symlink("d/f", native(root + "/l").constData()) == 0);
        QVERIFY(::mkfifo(native(root + "/p").constData(), 0600) == 0);
        const timespec times[2] = {{1700000000, 123456789}, {1700000000, 123456789}};
        QVERIFY(::chmod(native(root + "/d/f").constData(), 0751) == 0);
        QVERIFY(::utimensat(AT_FDCWD, native(root + "/d/f").constData(), times, 0) == 0);
        const Scan s(root);
        QVERIFY2(s.ok, qPrintable(s.error));
        QCOMPARE(s.entries.keys(), (QList<QByteArray>{"d", "d/f", "l", "p"}));
        const Entry f = s.entries["d/f"];
        QCOMPARE(f.type(), Manifest::Type::File);
        QCOMPARE(f.mode & 07777, 0751u);
        QCOMPARE(f.size, 5);
        QCOMPARE(f.mtimeNs, Q_INT64_C(1700000000123456789));
        QCOMPARE(f.sha256, sha("hello"));
        QCOMPARE(f.uid, quint32(::geteuid()));
        struct stat st;
        QVERIFY(::stat(native(root + "/d/f").constData(), &st) == 0);
        QCOMPARE(f.inode, quint64(st.st_ino));
        QCOMPARE(f.ctimeNs, qint64(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec);
        QCOMPARE(s.entries["d"].type(), Manifest::Type::Directory);
        QCOMPARE(s.entries["l"].type(), Manifest::Type::Link);
        QCOMPARE(s.entries["l"].target, QByteArray("d/f"));
        QCOMPARE(s.entries["p"].type(), Manifest::Type::Other);
    }
    void recordsDeviceNumbers() {
        // an existing device node: creating one with a number needs root
        Manifest::ScanOptions options;
        options.skip = [](const QByteArray &path) { return path != "null"; };
        const Scan s("/dev", options);
        QVERIFY2(s.entries.contains("null"), qPrintable(s.error));
        QCOMPARE(s.entries["null"].type(), Manifest::Type::Other);
        QCOMPARE(s.entries["null"].rdev, quint64(makedev(1, 3)));
    }
    void tooDeepTreesAreReported() {
        QString deep = "d";
        for (int level = 1; level < 258; ++level) deep += "/d";
        QVERIFY(QDir(root).mkpath(deep));
        const Scan s(root);
        QVERIFY(!s.ok);
        QCOMPARE(s.problems.size(), 1);
        QCOMPARE(s.problems[0].reason, QString("Too deeply nested"));
    }
    void neverFollowsSymlinks() {
        QVERIFY(QDir().mkpath(dir->filePath("outside")) && put(dir->filePath("outside/secret"), "s"));
        QVERIFY(::symlink("../outside", native(root + "/out").constData()) == 0);
        const Scan s(root);
        QVERIFY2(s.ok, qPrintable(s.error));
        QCOMPARE(s.entries.keys(), QList<QByteArray>{"out"});
    }
    void directorySwappedForALinkIsNotEntered() {
        QVERIFY(QDir().mkpath(root + "/d") && QDir().mkpath(dir->filePath("outside")) && put(dir->filePath("outside/secret"), "s"));
        Manifest::ScanOptions options;
        options.beforeOpen = [&](const QByteArray &path) {
            if (path == "d") { QTest::qSleep(20); QDir().rmdir(root + "/d"); QVERIFY(::symlink("../outside", native(root + "/d").constData()) == 0); }
        };
        const Scan s(root, options);
        QVERIFY(!s.ok);
        QVERIFY(!s.entries.contains("d/secret"));
        QCOMPARE(s.problems.size(), 2); // d, and the root it was replaced in
        QCOMPARE(s.problems[0].path, QByteArray("d"));
    }
    void staysOnOneMount() {
        QVERIFY(QDir().mkpath(root + "/mnt") && put(root + "/mnt/f", "x"));
        Manifest::ScanOptions options;
        options.afterStatx = [](const QByteArray &path, struct statx &sx) { if (path == "mnt") ++sx.stx_mnt_id; };
        const Scan s(root, options);
        QVERIFY(!s.ok);
        QVERIFY(s.entries.isEmpty());
        QCOMPARE(s.problems.size(), 1);
        QCOMPARE(s.problems[0].path, QByteArray("mnt"));
    }
    void refusesWithoutMountIds() {
        QVERIFY(put(root + "/f", "x"));
        for (const QByteArray &without : {QByteArray(), QByteArray("f")}) {
            Manifest::ScanOptions options;
            options.afterStatx = [without](const QByteArray &path, struct statx &sx) { if (path == without) sx.stx_mask &= ~STATX_MNT_ID; };
            const Scan s(root, options);
            QVERIFY(!s.ok);
            QVERIFY(s.entries.isEmpty());
        }
    }
    void changedDirectoryFailsTheScan_data() {
        QTest::addColumn<QByteArray>("when");
        QTest::addColumn<QString>("from");
        QTest::addColumn<QString>("to");
        QTest::addColumn<QByteArray>("reported");
        QTest::newRow("moved into a listed directory") << QByteArray("a/x") << "b/f" << "a/f" << QByteArray("a");
        QTest::newRow("moved out after its directory was seen") << QByteArray("b") << "b/f" << "a/f" << QByteArray("b");
        QTest::newRow("new in the root") << QByteArray("b") << "b/f" << "new" << QByteArray("");
    }
    void changedDirectoryFailsTheScan() {
        QFETCH(QByteArray, when);
        QFETCH(QString, from);
        QFETCH(QString, to);
        QFETCH(QByteArray, reported);
        QVERIFY(QDir().mkpath(root + "/a") && QDir().mkpath(root + "/b") && put(root + "/a/x", "x") && put(root + "/b/f", "f"));
        Manifest::ScanOptions options;
        options.beforeOpen = [&](const QByteArray &path) {
            if (path != when) return;
            QTest::qSleep(20); // past the kernel's coarse timestamp step
            QVERIFY(QFile::rename(root + "/" + from, root + "/" + to));
        };
        const Scan s(root, options);
        QVERIFY(!s.ok);
        QStringList paths;
        for (const Manifest::Problem &problem : s.problems) paths << problem.path;
        QVERIFY2(paths.contains(QString(reported)), qPrintable(paths.join(' ')));
    }
    void unreadableEntriesAreListed_data() {
        QTest::addColumn<bool>("hashed");
        QTest::newRow("hashed") << true;
        QTest::newRow("unhashed") << false;
    }
    void unreadableEntriesAreListed() {
        QFETCH(bool, hashed);
        if (::geteuid() == 0) QSKIP("root reads everything");
        QVERIFY(QDir().mkpath(root + "/d") && put(root + "/d/in", "x") && put(root + "/f", "x") && put(root + "/g", "y"));
        QVERIFY(::chmod(native(root + "/d").constData(), 0) == 0 && ::chmod(native(root + "/f").constData(), 0) == 0);
        Manifest::ScanOptions options;
        options.wantHash = [hashed](const Entry &) { return hashed; };
        const Scan s(root, options);
        ::chmod(native(root + "/d").constData(), 0700);
        QVERIFY(!s.ok);
        QCOMPARE(s.problems.size(), 2);
        QCOMPARE(s.problems[0].path, QByteArray("d"));
        QCOMPARE(s.problems[1].path, QByteArray("f"));
        QVERIFY(!s.entries.contains("f"));
        QVERIFY(s.entries.contains("g")); // the walk went on
        QCOMPARE(s.entries["g"].sha256.isEmpty(), !hashed);
    }
    void changeDuringHashingIsReported_data() {
        QTest::addColumn<bool>("grow");
        QTest::newRow("grows") << true;
        QTest::newRow("same size, mtime restored") << false;
    }
    void changeDuringHashingIsReported() {
        QFETCH(bool, grow);
        const QString path = root + "/f";
        QVERIFY(put(path, "aaaa"));
        struct stat old;
        QVERIFY(::stat(native(path).constData(), &old) == 0);
        Manifest::ScanOptions options;
        options.duringHash = [&](const QByteArray &) {
            QTest::qSleep(20); // past the kernel's coarse timestamp step
            const int fd = ::open(native(path).constData(), O_WRONLY);
            QVERIFY(fd >= 0 && ::pwrite(fd, "bbbbbb", grow ? 6 : 4, 0) > 0);
            const timespec times[2] = {old.st_atim, old.st_mtim};
            if (!grow) QVERIFY(::futimens(fd, times) == 0);
            ::close(fd);
        };
        const Scan s(root, options);
        QVERIFY(!s.ok);
        QVERIFY(s.entries.isEmpty());
        QCOMPARE(s.problems.size(), 1);
    }
    void skipAndCancel() {
        QVERIFY(QDir().mkpath(root + "/.darling-launcher") && put(root + "/.darling-launcher/x", "x") && put(root + "/a", "a") && put(root + "/b", "b"));
        Manifest::ScanOptions options;
        options.skip = [](const QByteArray &path) { return path == ".darling-launcher"; };
        QCOMPARE(Scan(root, options).entries.keys(), (QList<QByteArray>{"a", "b"}));
        std::atomic<bool> cancel{false};
        options.cancel = &cancel;
        options.duringHash = [&](const QByteArray &) { cancel = true; };
        const Scan s(root, options);
        QVERIFY(!s.ok);
        QCOMPARE(s.error, QString("Cancelled"));
        QVERIFY(s.entries.isEmpty());
        QVERIFY(s.problems.isEmpty());
    }
    void roundTripKeepsBytesAndReservedFields() {
        const QByteArray odd("n\xff\xfe \n\"%"), target("..\x80/t");
        QVERIFY(put(root + "/plain", "p"));
        const int fd = ::open((native(root) + "/" + odd).constData(), O_WRONLY | O_CREAT, 0600);
        QVERIFY(fd >= 0);
        ::close(fd);
        QVERIFY(::symlink(target.constData(), (native(root) + "/l").constData()) == 0);
        Scan s(root);
        QVERIFY2(s.ok, qPrintable(s.error));
        QVERIFY(s.entries.contains(odd));
        Entry &plain = s.entries["plain"];
        plain.cls = Manifest::Class::Library;
        plain.neededBy = QJsonArray{"App.app"};
        plain.mtimeNs = Q_INT64_C(1790000000123456789); // not representable as a double
        plain.rdev = 259;
        QString error;
        QByteArray written, read;
        QVector<Entry> entries;
        for (const QByteArray &key : {QByteArray("l"), odd, QByteArray("plain")}) entries << s.entries[key];
        QVERIFY2(Manifest::save(out, "sub/m", produce(entries), &error, &written), qPrintable(error));
        QVector<Entry> back;
        QVERIFY2(Manifest::load(out, "sub/m", [&](const Entry &e) { back << e; return true; }, &error, &read), qPrintable(error));
        QCOMPARE(read, written);
        QCOMPARE(written, sha(slurp(out + "/sub/m")));
        QCOMPARE(back.size(), 3);
        QCOMPARE(back[0].target, target);
        QCOMPARE(back[1].path, odd);
        QCOMPARE(back[2].cls, Manifest::Class::Library);
        QCOMPARE(back[2].neededBy, QJsonValue(QJsonArray{"App.app"}));
        QCOMPARE(back[2].mtimeNs, plain.mtimeNs);
        QCOMPARE(back[2].ctimeNs, plain.ctimeNs);
        QCOMPARE(back[2].inode, plain.inode);
        QCOMPARE(back[2].rdev, quint64(259));
        QCOMPARE(back[2].mode, plain.mode);
        QCOMPARE(back[2].uid, plain.uid);
        QCOMPARE(back[2].sha256, plain.sha256);
    }
    void saveIsPrivateAndAtomic() {
        QString error;
        QVERIFY2(Manifest::save(out, "m", produce({fileEntry("a")}), &error), qPrintable(error));
        struct stat st;
        QVERIFY(::stat(native(out + "/m").constData(), &st) == 0);
        QCOMPARE(st.st_mode & 07777, 0600u);
        const QByteArray old = slurp(out + "/m");
        QVERIFY(!Manifest::save(out, "m", [](const Manifest::Sink &sink) { sink(fileEntry("b")); return false; }, &error));
        QCOMPARE(slurp(out + "/m"), old);
        // a scan with problems must not replace a good manifest
        QVERIFY(put(root + "/a", "a") && put(root + "/b", "b"));
        Manifest::ScanOptions options;
        options.afterStatx = [](const QByteArray &path, struct statx &sx) { if (path == "a") ++sx.stx_mnt_id; };
        QVERIFY(!Manifest::save(out, "m", scanned(root, options, &error), &error));
        QVERIFY2(error.contains("could not be scanned"), qPrintable(error));
        QCOMPARE(slurp(out + "/m"), old);
        QCOMPARE(QDir(out).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{"m"});
    }
    void saveRefusesBadPaths() {
        QString error;
        for (const QVector<Entry> &entries : {QVector<Entry>{fileEntry("a"), fileEntry("a")}, QVector<Entry>{fileEntry("b"), fileEntry("a")},
                                              QVector<Entry>{fileEntry("../a")}, QVector<Entry>{fileEntry("/a")}}) {
            QVERIFY(!Manifest::save(out, "m", produce(entries), &error));
            QVERIFY(!QFile::exists(out + "/m"));
        }
    }
    void walkOrderIsAccepted() {
        QVERIFY(QDir().mkpath(root + "/a") && put(root + "/a/z", "1") && put(root + "/a.b", "2") && put(root + "/a-", "3"));
        QString error;
        QVERIFY2(Manifest::save(out, "m", scanned(root, {}, &error), &error), qPrintable(error));
        QVERIFY2(Manifest::load(out, "m", ignore, &error), qPrintable(error));
    }
    // The Python reader is tested against this file, so it has to stay what save() writes.
    void theCommittedFixtureIsSavedAgainByteForByte() {
        const QFileInfo fixture(QFINDTESTDATA("fixtures/written-by-cpp.manifest"));
        QVERIFY(fixture.isFile());
        QVector<Entry> entries;
        QString error;
        QVERIFY2(Manifest::load(fixture.path(), fixture.fileName(), [&](const Entry &e) { entries.append(e); return true; }, &error),
                 qPrintable(error));
        QVERIFY2(Manifest::save(out, "m", produce(entries), &error), qPrintable(error));
        QCOMPARE(slurp(out + "/m"), slurp(fixture.filePath()));
    }
    void loadRefusesDamagedFiles() {
        QString error;
        QVERIFY(Manifest::save(out, "m", produce({fileEntry("a"), fileEntry("b")}), &error));
        const QByteArray good = slurp(out + "/m");
        QVERIFY(loads(good, &error));
        const QList<QByteArray> lines = good.split('\n');
        const QByteArray header = lines[0] + '\n', a = lines[1] + '\n', b = lines[2] + '\n', trailer = lines[3] + '\n';

        QByteArray future = header;
        future.replace("\"version\":1", "\"version\":2");
        QVERIFY(!loads(sealed(future + a + b, 2), &error));
        QCOMPARE(error, QString("Unknown manifest version"));
        for (const int cut : {0, int(header.size()), int(good.size() - trailer.size()), int(good.size() - 1)})
            QVERIFY2(!loads(good.left(cut), &error), qPrintable(QString::number(cut)));
        QByteArray flipped = good;
        flipped.replace("\"path\":\"b\"", "\"path\":\"c\"");
        QVERIFY(!loads(flipped, &error));
        QVERIFY(!loads(header + a + trailer, &error));
        QVERIFY(!loads(good + a, &error));
        QVERIFY(!loads(sealed(header + a + b, 3), &error));
        QVERIFY(!loads(sealed(header + a + a, 2), &error));
        QCOMPARE(error, QString("Manifest has a duplicate or misordered path"));
        QByteArray escape = a;
        escape.replace("\"path\":\"a\"", "\"path\":\"../a\"");
        QVERIFY(!loads(sealed(header + escape, 1), &error));
        QCOMPARE(error, QString("Manifest has an invalid entry: bad path"));
        // fields a newer version might add, in each kind of line
        QByteArray extra = a;
        extra.replace("{", "{\"acl\":1,");
        QVERIFY(!loads(sealed(header + extra, 1), &error));
        QCOMPARE(error, QString("Manifest has an invalid entry: unknown field acl"));
        // each would otherwise read as 0, the number of a whiteout
        for (const char *rdev : {"\"259\"", "null", "1.5", "-1", "0"}) {
            QByteArray bad = a;
            bad.replace("{", QByteArray("{\"rdev\":") + rdev + ",");
            QVERIFY2(!loads(sealed(header + bad, 1), &error), rdev);
            QCOMPARE(error, QString("Manifest has an invalid entry: bad rdev"));
        }
        QByteArray head = header;
        head.replace("{", "{\"acl\":1,");
        QVERIFY(!loads(sealed(head + a, 1), &error));
        QCOMPARE(error, QString("Manifest header has an unknown field acl"));
        QByteArray tail = sealed(header + a, 1).mid(header.size() + a.size());
        tail.replace("{", "{\"acl\":1,");
        QVERIFY(!loads(header + a + tail, &error));
        QCOMPARE(error, QString("Manifest trailer has an unknown field acl"));
    }
    void recordsOverlayMarkers() {
        QVERIFY(QDir().mkpath(root + "/opaque") && QDir().mkpath(root + "/moved") && put(root + "/copied", "x") && put(root + "/plain", "x"));
        const auto mark = [&](const char *path, const char *name, const QByteArray &value) {
            return ::setxattr(native(root + "/" + path).constData(), name, value.constData(), size_t(value.size()), 0) == 0;
        };
        QVERIFY(mark("opaque", "user.overlay.opaque", "y") && mark("moved", "user.overlay.redirect", QByteArray("/o\xffld"))
                && mark("copied", "user.overlay.metacopy", QByteArray()) && mark("plain", "user.other", "y"));
        QString error;
        QVERIFY2(Manifest::save(out, "m", scanned(root, {}, &error), &error), qPrintable(error));
        QMap<QByteArray, Entry> back;
        QVERIFY2(Manifest::load(out, "m", [&](const Entry &e) { back.insert(e.path, e); return true; }, &error), qPrintable(error));
        using Overlay = QMap<QByteArray, QByteArray>;
        QCOMPARE(back["opaque"].overlay, (Overlay{{"opaque", "y"}}));
        QCOMPARE(back["moved"].overlay, (Overlay{{"redirect", QByteArray("/o\xffld")}}));
        QCOMPARE(back["copied"].overlay, (Overlay{{"metacopy", QByteArray()}}));
        QVERIFY(back["plain"].overlay.isEmpty());
        QCOMPARE(back["opaque"].marker("opaque"), Manifest::Marker::Set);
        QCOMPARE(back["plain"].marker("opaque"), Manifest::Marker::Unknown);
        // an unhashed file is opened for its attributes all the same
        Manifest::ScanOptions options;
        options.wantHash = [](const Entry &) { return false; };
        QCOMPARE(Scan(root, options).entries["copied"].marker("metacopy"), Manifest::Marker::Set);
    }
    void changesAreFound_data() {
        QTest::addColumn<QString>("how");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<int>("rehashed");
        QTest::newRow("untouched") << "" << "" << 0;
        QTest::newRow("attributes") << "xattr" << "d was changed" << 0;
        // same size and an older time, which "newer than" would miss
        QTest::newRow("older replacement") << "older" << "d/f was changed" << 1;
        QTest::newRow("touched only") << "touch" << "" << 1;
        QTest::newRow("replaced by an equal file") << "same" << "" << 1;
        QTest::newRow("mode") << "mode" << "d/f was changed" << 1;
        QTest::newRow("folder mode") << "foldermode" << "d was changed" << 0;
        QTest::newRow("link target") << "link" << "l was changed" << 0;
        QTest::newRow("type") << "type" << "d/f was changed" << 0;
        QTest::newRow("added, odd name") << "add" << "d/%0A%FF was added" << 0;
        QTest::newRow("removed") << "remove" << "d/f was removed" << 0;
        QTest::newRow("unreadable") << "unreadable" << "the files cannot be checked: " << 0;
        QTest::newRow("other manifest") << "digest" << "the manifest m does not describe what was installed" << 0;
        QTest::newRow("damaged manifest") << "damaged" << "the manifest m cannot be read: " << 0;
        QTest::newRow("no manifest") << "missing" << "the manifest m cannot be read: " << 0;
        QTest::newRow("no tree") << "tree" << "the files cannot be checked: " << 0;
    }
    void changesAreFound() {
        QFETCH(QString, how);
        QFETCH(QString, expected);
        QFETCH(int, rehashed);
        const QString file = root + "/d/f";
        QVERIFY(QDir().mkpath(root + "/d") && put(file, "hello"));
        QVERIFY(::symlink("d/f", native(root + "/l").constData()) == 0);
        const auto date = [&](time_t when) {
            const timespec times[2] = {{when, 0}, {when, 0}};
            return ::utimensat(AT_FDCWD, native(file).constData(), times, 0) == 0;
        };
        QVERIFY(date(1700000000));
        QString error;
        QVERIFY2(Manifest::save(out, "m", scanned(root, {}, &error), &error), qPrintable(error));
        QByteArray all;
        QVERIFY2(Manifest::load(out, "m", [&](const Entry &e) { all += Manifest::shipped(e); return true; }, &error), qPrintable(error));
        QByteArray digest = sha(all);
        QTest::qSleep(20); // past the granularity of file times
        if (how == "xattr") QVERIFY(::setxattr(native(root + "/d").constData(), "user.overlay.opaque", "y", 1, 0) == 0);
        if (how == "older") QVERIFY(put(file, "HELLO") && date(1600000000));
        if (how == "touch") QVERIFY(date(1800000000));
        if (how == "same") QVERIFY(put(root + "/new", "hello") && ::rename(native(root + "/new").constData(), native(file).constData()) == 0);
        if (how == "mode") QVERIFY(::chmod(native(file).constData(), 0755) == 0);
        if (how == "foldermode") QVERIFY(::chmod(native(root + "/d").constData(), 0700) == 0);
        if (how == "link") QVERIFY(QFile::remove(root + "/l") && ::symlink("d", native(root + "/l").constData()) == 0);
        if (how == "type") QVERIFY(QFile::remove(file) && ::symlink("x", native(file).constData()) == 0);
        if (how == "add") QVERIFY(::mknod(QByteArray(native(root) + "/d/\n\xff").constData(), S_IFREG | 0600, 0) == 0);
        if (how == "remove") QVERIFY(QFile::remove(file));
        if (how == "unreadable") QVERIFY(::chmod(native(file).constData(), 0) == 0);
        if (how == "damaged") QVERIFY(put(out + "/m", slurp(out + "/m").chopped(1)));
        if (how == "missing") QVERIFY(QFile::remove(out + "/m"));
        if (how == "digest") digest = QByteArray(64, '0');
        if (how == "unreadable" && ::geteuid() == 0) QSKIP("root reads everything");
        int hashed = 0;
        const QString got = Manifest::changes(how == "tree" ? root + "/none" : root, out, "m", digest, &hashed);
        if (expected.endsWith(": ")) QVERIFY2(got.startsWith(expected), qPrintable(got));
        else QCOMPARE(got, expected);
        QCOMPARE(hashed, rehashed);
    }
    void theShippedDigestIgnoresWhenAndWhereAFileWasUnpacked() {
        Entry e = fileEntry("a");
        e.sha256 = QByteArray(64, '1');
        Entry later = e;
        later.uid = 7;
        later.size = 9; later.mtimeNs = 1; later.ctimeNs = 2; later.inode = 3;
        QCOMPARE(Manifest::shipped(later), Manifest::shipped(e));
        for (const int what : {0, 1, 2}) {
            Entry other = e;
            if (what == 0) other.sha256 = QByteArray(64, '2');
            if (what == 1) other.mode = S_IFREG | 0755;
            if (what == 2) other.path = "b";
            QVERIFY(Manifest::shipped(other) != Manifest::shipped(e));
        }
    }
    void boundedMemoryOnALargeTree() {
        constexpr int dirs = 440, files = 99; // 44,000 entries, the files empty so the test writes no data
        for (int d = 0; d < dirs; ++d) {
            const QString sub = root + QString("/usr-lib-directory-%1").arg(d, 4, 10, QChar('0'));
            QVERIFY(QDir().mkdir(sub));
            for (int f = 0; f < files; ++f) QVERIFY(put(sub + QString("/a-reasonably-long-file-name-%1.dylib").arg(f), {}));
        }
        QVERIFY(put("/proc/self/clear_refs", "5")); // resets the peak
        const qint64 start = memoryKiB("VmRSS:");
        QString error;
        QElapsedTimer timer;
        timer.start();
        QVERIFY2(Manifest::save(out, "m", scanned(root, {}, &error), &error), qPrintable(error));
        const qint64 saveMs = timer.restart();
        int count = 0;
        QVERIFY2(Manifest::load(out, "m", [&](const Entry &) { ++count; return true; }, &error), qPrintable(error));
        const qint64 loadMs = timer.elapsed(), grownKiB = memoryKiB("VmHWM:") - start;
        QCOMPARE(count, dirs * (files + 1));
        qInfo("entries %d, scan+save %lld ms, load %lld ms, peak growth %lld KiB, manifest %lld bytes", count,
              saveMs, loadMs, grownKiB, QFileInfo(out + "/m").size());
        QVERIFY2(grownKiB < 8 * 1024, "streaming must not hold the manifest in memory");
    }
};
QTEST_GUILESS_MAIN(ManifestTest)
#include "manifest_test.moc"
