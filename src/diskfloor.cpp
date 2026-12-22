// SPDX-License-Identifier: GPL-3.0-or-later
#include "diskfloor.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QUuid>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>

namespace {
// Metadata can still grow while unallocated space holds one more DUP chunk pair.
const qint64 kMinUnallocated = qint64(2) << 30;
const int kFullPercent = 90;

QString gib(qint64 bytes) { return QString::number(double(bytes) / double(qint64(1) << 30), 'f', 1) + " GiB"; }
// The nearest existing entry at or above path. A dangling link or an unreachable folder is an error, not an absent one.
bool existingAncestor(const QString &requested, QByteArray *found, QString *error) {
    QString path = QDir::cleanPath(QFileInfo(requested).absoluteFilePath());
    struct stat st;
    while (::lstat(QFile::encodeName(path).constData(), &st) != 0 && errno == ENOENT && path != "/") path = QFileInfo(path).path();
    *found = QFile::encodeName(path);
    if (::stat(found->constData(), &st) == 0) return true;
    *error = "Cannot reach " + path + ": " + QString::fromLocal8Bit(strerror(errno));
    return false;
}
bool readNumber(const QString &path, qint64 *out) {
    QFile f(path);
    bool ok = false;
    if (f.open(QIODevice::ReadOnly)) *out = f.readAll().trimmed().toLongLong(&ok);
    return ok;
}
// Raw bytes per data byte, from the profile folder(s) under allocation/data; 0 when unknown.
int dataCopies(const QString &fs) {
    static const QHash<QString, int> copies{{"single", 1}, {"raid0", 1}, {"raid5", 1}, {"raid6", 1}, {"dup", 2}, {"raid1", 2},
                                            {"raid10", 2}, {"raid1c3", 3}, {"raid1c4", 4}};
    int result = 0;
    for (const QString &profile : QDir(fs + "/allocation/data").entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        result = qMax(result, copies.value(profile));
    return result;
}
}

namespace DiskFloor {
QString spaceError(qint64 free, qint64 needed) {
    if (free - needed >= kFloor) return {};
    return "Not enough disk space: " + gib(free) + " free, this needs " + gib(needed) + " and " + gib(kFloor) + " must stay free.";
}

bool btrfsUuid(const QString &path, QString *uuid, QString *error) {
    uuid->clear();
    QByteArray target;
    if (!existingAncestor(path, &target, error)) return false;
    SafeFs::Fd fd(::open(target.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    struct statfs fs;
    if (fd.fd < 0 || ::fstatfs(fd.fd, &fs) != 0) {
        *error = "Cannot inspect the filesystem of " + path + ": " + QString::fromLocal8Bit(strerror(errno));
        return false;
    }
    if (quint32(fs.f_type) != BTRFS_SUPER_MAGIC) return true;
    // st_dev on btrfs is anonymous (per subvolume), so ask the filesystem itself.
    btrfs_ioctl_fs_info_args info = {};
    if (::ioctl(fd.fd, BTRFS_IOC_FS_INFO, &info) != 0) {
        *error = "Cannot read the btrfs identity of " + path + ": " + QString::fromLocal8Bit(strerror(errno));
        return false;
    }
    *uuid = QUuid::fromRfc4122(QByteArray(reinterpret_cast<const char *>(info.fsid), 16)).toString(QUuid::WithoutBraces);
    return true;
}

QString metadataError(const QString &sysfsRoot, const QString &uuid, qint64 fsBytes) {
    const QString fs = sysfsRoot + "/" + uuid;
    const QString unreadable = "Cannot read the btrfs allocation under " + fs + ", so free metadata space is unknown.";
    qint64 total = 0, used = 0, reserved = 0, pinned = 0;
    const QString meta = fs + "/allocation/metadata/";
    if (!readNumber(meta + "total_bytes", &total) || !readNumber(meta + "bytes_used", &used)
        || !readNumber(meta + "bytes_reserved", &reserved) || !readNumber(meta + "bytes_pinned", &pinned) || total <= 0)
        return unreadable;
    qint64 unallocated = 0;
    const QStringList devices = QDir(fs + "/devices").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (devices.isEmpty()) return unreadable;
    for (const QString &device : devices) {
        qint64 sectors = 0;
        if (!readNumber(fs + "/devices/" + device + "/size", &sectors)) return unreadable;
        unallocated += sectors * 512;
    }
    const int copies = dataCopies(fs);
    if (!copies) return "Cannot read the btrfs data profile under " + fs + ", so free metadata space is unknown.";
    unallocated = qMin(unallocated, fsBytes * copies);
    for (const char *kind : {"data", "metadata", "system"}) {
        qint64 allocated = 0;
        if (!readNumber(fs + "/allocation/" + kind + "/disk_total", &allocated)) return unreadable;
        unallocated -= allocated;
    }
    const qint64 busy = used + reserved + pinned;
    if (double(busy) * 100 < double(total) * kFullPercent || unallocated >= kMinUnallocated) return {};
    return "btrfs metadata is nearly full: " + gib(busy) + " of " + gib(total) + " used and only " + gib(unallocated)
           + " unallocated. Free space or run a balance first.";
}

QString error(const QString &path, qint64 needed, const QString &sysfsRoot) {
    QByteArray target;
    QString why;
    if (!existingAncestor(path, &target, &why)) return why;
    struct statvfs vfs;
    if (::statvfs(target.constData(), &vfs) != 0)
        return "Cannot read the free space of " + path + ": " + QString::fromLocal8Bit(strerror(errno));
    const QString space = spaceError(qint64(vfs.f_bavail) * qint64(vfs.f_frsize), needed);
    if (!space.isEmpty()) return space;
    QString uuid;
    if (!btrfsUuid(path, &uuid, &why)) return why;
    return uuid.isEmpty() ? QString() : metadataError(sysfsRoot, uuid, qint64(vfs.f_blocks) * qint64(vfs.f_frsize));
}
}
