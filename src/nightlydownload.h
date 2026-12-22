// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nightlies.h"
#include <QObject>
#include <atomic>
#include <functional>

// Resumable download of one nightly's SHA256SUMS, macho and host archives. The checks detect corruption and a
// changed object only: the checksums come from the same bucket as the files, so they do not show who made them.
class NightlyDownloader : public QObject {
    Q_OBJECT
public:
    enum class Status { Complete, Cancelled, Failed };
    // macho, host and sums are the verified files, set only when Complete.
    struct Result { Status status = Status::Failed; QString error, macho, host, sums; };
    struct Options {
        // Empty while `needed` more bytes may be written below path, else why not. Null means DiskFloor::error.
        std::function<QString(const QString &path, qint64 needed)> preflight;
        QUrl baseUrl = QUrl(Nightlies::kBucketUrl); // for tests; plain http is accepted for 127.0.0.1 only
        int stallMs = 30000, rateWindowMs = 60000, retries = 4, backoffMs = 1000; // see kMinBytesPerSecond too
        qint64 floorEveryBytes = qint64(64) << 20; // preflight is asked again after this much was written
    };
    explicit NightlyDownloader(const Options &options, QObject *parent = nullptr);
    // Blocks in a local event loop; needs a QCoreApplication. dir is created with mode 0700 and its own name must
    // not be a symlink. Partial files stay for the next run unless their content is wrong.
    Result run(const Nightly &build, const QString &dir);
    // Safe from a signal handler or another thread. It stays set: use a new object to try again.
    void cancel() { cancelled = true; }
signals:
    void progress(qint64 done, qint64 total); // bytes, over all three files
    void note(const QString &text);           // why a transfer started over or is being retried
private:
    Options options;
    std::atomic<bool> cancelled{false};
};
