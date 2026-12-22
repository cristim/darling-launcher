// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QDate>
#include <QDateTime>
#include <QList>
#include <QMap>
#include <QString>
#include <QUrl>

// darlinghq's public binary nightlies, listed from the bucket behind https://downloads.darlinghq.org/#/nightly/.
// Nightlies are not signed, and SHA256SUMS comes from the same bucket: it detects corruption, not tampering.
struct NightlyAsset {
    QString name;   // file name without the folder; empty when the file is missing
    QUrl url;
    qint64 size = 0;
    QByteArray md5; // base64 as listed; empty when the server gives none
};
struct Nightly {
    QString id, sha; // id is nightly-<date>-<sha10>
    QDate date;
    QDateTime modified; // newest usable file of the build; invalid when there is none
    NightlyAsset macho, host, sums;
    QMap<QString, QString> problems; // why a listed file is not usable, keyed "macho", "host", "sha256sums"
    bool complete() const { return !macho.name.isEmpty() && !host.name.isEmpty() && !sums.name.isEmpty(); }
};

namespace Nightlies {
extern const char *const kBucketUrl;
// The largest archive the installer takes; it includes this header to share the value.
constexpr qint64 kMaxArchiveBytes = qint64(2) << 30;
// `darling status`, which a nightly is checked with before it is run, arrived late on 2026-12-17 (darlinghq/darling
// cb1679e5c), so builds dated up to that day cannot be used. An installed one is also checked by its binary.
inline bool tooOld(const QDate &date) { return date < QDate(2026, 12, 18); }
constexpr const char *kTooOld = "is too old to use: it has no `darling status`. Pick a nightly dated 2026-12-18 or later.";
// Newest first, incomplete builds included. arch is "x86_64" or "arm64". Needs a QCoreApplication.
// unrecognised counts objects under nightly/ that are no known file; it fails when there are some and no build at all.
// baseUrl and timeoutMs (for the whole listing) are arguments for tests only.
bool list(const QString &arch, QList<Nightly> *out, QString *error, const QUrl &baseUrl = QUrl(kBucketUrl), int timeoutMs = 30000,
          int *unrecognised = nullptr);
}
