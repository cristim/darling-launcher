// SPDX-License-Identifier: GPL-3.0-or-later
#include "diskfloor.h"
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <unistd.h>

static const qint64 G = qint64(1) << 30;
static void put(const QString &path, qint64 value) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(QByteArray::number(value) + "\n");
}
// A 100 GiB device with the given metadata usage and allocated raw bytes.
static void fakeFs(const QString &fs, qint64 metaUsed, qint64 allocated, qint64 reserved = 0, qint64 pinned = 0) {
    put(fs + "/allocation/metadata/total_bytes", 10 * G);
    put(fs + "/allocation/metadata/bytes_used", metaUsed);
    put(fs + "/allocation/metadata/bytes_reserved", reserved);
    put(fs + "/allocation/metadata/bytes_pinned", pinned);
    put(fs + "/allocation/metadata/disk_total", 20 * G);
    put(fs + "/allocation/data/disk_total", allocated - 20 * G - G);
    put(fs + "/allocation/system/disk_total", G);
    put(fs + "/devices/sda1/size", 100 * G / 512);
    QVERIFY(QDir().mkpath(fs + "/allocation/data/single"));
}

class DiskFloorTest : public QObject {
    Q_OBJECT
private slots:
    void floorIsKeptAfterTheWrite() {
        QVERIFY(DiskFloor::spaceError(8 * G, 2 * G).isEmpty());
        const QString error = DiskFloor::spaceError(8 * G - 1, 2 * G);
        QVERIFY2(error.contains("8.0 GiB free") && error.contains("needs 2.0 GiB") && error.contains("6.0 GiB"), qPrintable(error));
    }
    void errorChecksSpaceForAPathThatDoesNotExistYet() {
        QTemporaryDir d;
        QVERIFY(DiskFloor::error(d.path() + "/not/yet", qint64(1) << 60).contains("Not enough disk space"));
    }
    void danglingAndInaccessiblePathsAreRefused() {
        QTemporaryDir d;
        QVERIFY(QFile::link("/nonexistent-target", d.path() + "/dangling"));
        for (const char *path : {"/dangling", "/dangling/below"}) QVERIFY(DiskFloor::error(d.path() + path, 0).startsWith("Cannot reach"));
        QVERIFY(QDir().mkdir(d.path() + "/locked") && QFile::setPermissions(d.path() + "/locked", {}));
        const QString error = DiskFloor::error(d.path() + "/locked/below", 0);
        QFile::setPermissions(d.path() + "/locked", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        if (::geteuid() != 0) QVERIFY2(error.startsWith("Cannot reach"), qPrintable(error));
    }
    void theSmallerOfPartitionAndFilesystemSizeCounts() {
        QTemporaryDir d;
        fakeFs(d.path() + "/u", 9 * G, 98 * G);
        QVERIFY(DiskFloor::metadataError(d.path(), "u", 200 * G).isEmpty());
        QVERIFY(DiskFloor::metadataError(d.path(), "u", 99 * G).contains("nearly full"));
    }
    void mirroredDataDoesNotShrinkTheFilesystem() {
        QTemporaryDir d;
        fakeFs(d.path() + "/u", 9 * G, 98 * G);
        QVERIFY(!DiskFloor::metadataError(d.path(), "u", 50 * G).isEmpty());
        QVERIFY(QDir().rename(d.path() + "/u/allocation/data/single", d.path() + "/u/allocation/data/raid1"));
        QCOMPARE(DiskFloor::metadataError(d.path(), "u", 50 * G), QString());
        QVERIFY(QDir(d.path() + "/u/allocation/data/raid1").removeRecursively());
        QVERIFY(DiskFloor::metadataError(d.path(), "u", 50 * G).contains("data profile"));
    }
    void fullMetadataWithoutRoomToGrowIsRefused() {
        QTemporaryDir d;
        fakeFs(d.path() + "/u", 9 * G, 99 * G);
        const QString error = DiskFloor::metadataError(d.path(), "u", 100 * G);
        QVERIFY2(error.contains("9.0 GiB of 10.0 GiB") && error.contains("1.0 GiB unallocated"), qPrintable(error));
    }
    void reservedAndPinnedCountAsUsed() {
        QTemporaryDir d;
        fakeFs(d.path() + "/u", 8 * G, 99 * G, G / 2, G / 2);
        QVERIFY(!DiskFloor::metadataError(d.path(), "u", 100 * G).isEmpty());
    }
    void metadataWithRoomIsAccepted() {
        QTemporaryDir d;
        fakeFs(d.path() + "/low", 8 * G, 99 * G);
        fakeFs(d.path() + "/growable", 9 * G, 98 * G);
        QCOMPARE(DiskFloor::metadataError(d.path(), "low", 100 * G), QString());
        QCOMPARE(DiskFloor::metadataError(d.path(), "growable", 100 * G), QString());
    }
    void unreadableAllocationIsRefused_data() {
        QTest::addColumn<QString>("missing");
        for (const char *name : {"allocation/metadata/total_bytes", "allocation/metadata/bytes_used", "allocation/data/disk_total", "devices/sda1/size"})
            QTest::newRow(name) << QString(name);
        QTest::newRow("devices") << "devices";
    }
    void unreadableAllocationIsRefused() {
        QFETCH(QString, missing);
        QTemporaryDir d;
        fakeFs(d.path() + "/u", G, 30 * G);
        const QString path = d.path() + "/u/" + missing;
        QVERIFY(missing == "devices" ? QDir(path).removeRecursively() : QFile::remove(path));
        QVERIFY(DiskFloor::metadataError(d.path(), "u", 100 * G).contains("unknown"));
    }
    // Runs against the build folder's own filesystem, so it only means something on btrfs.
    void btrfsIsIdentifiedAndItsMetadataChecked() {
        const QString here = QCoreApplication::applicationDirPath();
        QString uuid, error;
        QVERIFY2(DiskFloor::btrfsUuid(here, &uuid, &error), qPrintable(error));
        if (uuid.isEmpty()) QSKIP("not on btrfs");
        QVERIFY(QFileInfo("/sys/fs/btrfs/" + uuid + "/allocation").isDir());
        if (!DiskFloor::error(here, 0).isEmpty()) QSKIP("this filesystem is itself below the floor");
        QTemporaryDir sysfs;
        QVERIFY(DiskFloor::error(here, 0, sysfs.path()).contains("unknown"));
        fakeFs(sysfs.path() + "/" + uuid, 9 * G, 99 * G);
        QVERIFY(DiskFloor::error(here, 0, sysfs.path()).contains("nearly full"));
    }
};
QTEST_GUILESS_MAIN(DiskFloorTest)
#include "diskfloor_test.moc"
