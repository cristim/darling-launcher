// SPDX-License-Identifier: GPL-3.0-or-later
#include "manifest.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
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
};
QTEST_GUILESS_MAIN(ManifestTest)
#include "manifest_test.moc"
