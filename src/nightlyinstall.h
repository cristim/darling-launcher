// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nightlies.h"
#include "nightliescli.h"
#include "releases.h"
#include <QTextStream>
namespace LauncherNightly {
// The 20261221 build is 1.6 GB unpacked.
constexpr qint64 maxUnpackedBytes = qint64(8) << 30;
struct Request {
    QString macho, host, sums, dataRoot;
    QString arch = LauncherReleases::hostArchitecture();
    qint64 maxArchive = Nightlies::kMaxArchiveBytes, maxUnpacked = maxUnpackedBytes;
    LauncherReleases::Cancelled cancelled;
};
// id is nightly-<date>-<sha10> and runtime <dataRoot>/runtimes/<id>, both set only when installed.
struct Result { LauncherReleases::InstallStatus status = LauncherReleases::InstallStatus::Failed; QString error, id, runtime; };
// Asked before the archive copies and again before extraction; a non-empty answer stops the install.
using DiskCheck = std::function<QString(const QString &path, qint64 needed)>;
// Installs the macho and host archives of one nightly, without root, as one tree, unless the store's limit of
// installed nightlies is reached. diskFloor is DiskFloor::error outside tests.
Result install(const Request &request, const DiskCheck &diskFloor);
}
#define NIGHTLY_INSTALL_USAGE "usage: darling-launcher nightly install <id> [--json]\n" \
    "       darling-launcher nightly install --macho FILE --host FILE --sums FILE [--json]\n" UNSIGNED_NOTICE
// `darling-launcher nightly install`; args follow the verb. An id from `nightly list` is downloaded into
// <data root>/downloads first and removed from there once installed. Progress goes to err. --json and exit codes
// follow `nightly list`: 0 installed, 2 usage, 3 refused, failed or cancelled, 4 output not written. bucket is for tests.
int nightlyInstallMain(const QStringList &args, QTextStream &out, QTextStream &err, const QUrl &bucket = QUrl(Nightlies::kBucketUrl));
