// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QString>

// Preflight for anything that writes a lot (nightly download and install). Errors are one line, empty when fine.
namespace DiskFloor {
constexpr qint64 kFloor = qint64(6) << 30;
// path need not exist yet; its nearest existing parent decides the filesystem. sysfsRoot is for tests.
QString error(const QString &path, qint64 needed, const QString &sysfsRoot = QStringLiteral("/sys/fs/btrfs"));
QString spaceError(qint64 free, qint64 needed);
// *uuid stays empty when path is not on btrfs. Needs no root.
bool btrfsUuid(const QString &path, QString *uuid, QString *error);
// fsBytes is the size statfs reports: the filesystem (below the partition until resized to fill it) divided by the data copies.
QString metadataError(const QString &sysfsRoot, const QString &uuid, qint64 fsBytes);
}
