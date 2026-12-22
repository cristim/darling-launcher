// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlydownload.h"
#include "diskfloor.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QTimer>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using Status = NightlyDownloader::Status;
using Result = NightlyDownloader::Result;
// A transfer slower than this over a whole window is dropped, so that a trickle cannot go on for ever.
constexpr qint64 kMinBytesPerSecond = 4 * 1024;
constexpr int kLeftoverDays = 7;
// Retry and Restart differ: a restart drops the partial file and does not use up an attempt.
struct Outcome { enum Kind { Done, Retry, Restart, Fail, Corrupt, Cancelled } kind = Done; QString why; };

QString osError() { return QString::fromLocal8Bit(strerror(errno)); }

QByteArray validatorOf(const QNetworkReply &reply) {
    const QByteArray etag = reply.rawHeader("ETag");
    return etag.isEmpty() || etag.startsWith("W/") ? reply.rawHeader("Last-Modified") : etag;
}

bool writeAt(int fd, const QByteArray &data, qint64 offset) {
    for (qint64 done = 0; done < data.size();) {
        const ssize_t n = ::pwrite(fd, data.constData() + done, size_t(data.size() - done), offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

// Empty when the first `size` bytes match the listed MD5 and, when given, the SHA-256.
QString digestError(int fd, const NightlyAsset &asset, const QByteArray &sha256, const std::atomic<bool> &cancelled) {
    QCryptographicHash md5(QCryptographicHash::Md5), sha(QCryptographicHash::Sha256);
    QByteArray buffer(1 << 20, Qt::Uninitialized);
    for (qint64 offset = 0; offset < asset.size;) {
        if (cancelled) return "Cancelled";
        const qint64 length = qMin<qint64>(buffer.size(), asset.size - offset);
        if (!SafeFs::preadFull(fd, buffer.data(), length, offset)) return "cannot read it back";
        md5.addData(QByteArrayView(buffer.constData(), length));
        sha.addData(QByteArrayView(buffer.constData(), length));
        offset += length;
    }
    if (!asset.md5.isEmpty() && md5.result().toBase64() != asset.md5) return "its MD5 differs from the one in the listing";
    if (!sha256.isEmpty() && sha.result().toHex() != sha256) return "its SHA-256 differs from the one in SHA256SUMS";
    return {};
}

// One request for the bytes of `asset` from *have on. `etag` is the saved one and is replaced when a body starts over;
// startOver must empty the file and save the new etag.
Outcome transfer(QNetworkAccessManager &network, const NightlyAsset &asset, int fd, qint64 *have, const QByteArray &etag,
                 const NightlyDownloader::Options &options, const std::atomic<bool> &cancelled,
                 const std::function<bool(const QByteArray &etag)> &startOver, const std::function<QString()> &progressed,
                 const std::function<void(const QString &)> &note) {
    QNetworkRequest request(asset.url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setRawHeader("Accept-Encoding", "identity"); // offsets are those of the stored object
    const qint64 offset = *have;
    if (offset > 0) {
        request.setRawHeader("Range", "bytes=" + QByteArray::number(offset) + "-");
        request.setRawHeader("If-Range", etag); // the bucket ignores it, so the answer's validator is compared too
    }
    QScopedPointer<QNetworkReply> reply(network.get(request));
    reply->setReadBufferSize(1 << 20);
    QEventLoop loop;
    QTimer stall, poll, rate;
    stall.setSingleShot(true);
    qint64 received = 0; // in the current rate window
    Outcome outcome;
    bool decided = false, accepted = false;
    auto stop = [&](Outcome::Kind kind, const QString &why) {
        if (outcome.kind == Outcome::Done) outcome = {kind, why};
        reply->abort();
    };
    auto decide = [&] { // on the first sight of the response headers
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!status) return;
        decided = true;
        if (status == 206) {
            const QByteArray range = "bytes " + QByteArray::number(offset) + "-" + QByteArray::number(asset.size - 1)
                                     + "/" + QByteArray::number(asset.size);
            if (offset == 0) return stop(Outcome::Fail, "The server answered a whole-file request with a part of it.");
            if (reply->rawHeader("Content-Range") != range) return stop(Outcome::Restart, "the server sent another range than asked");
            if (validatorOf(*reply) != etag) return stop(Outcome::Restart, "the file on the server has changed");
            accepted = true;
        } else if (status == 200) {
            const QVariant length = reply->header(QNetworkRequest::ContentLengthHeader);
            if (length.isValid() && length.toLongLong() != asset.size)
                return stop(Outcome::Fail, "The server's file differs in size from the listing. List the nightlies again.");
            if (offset > 0) note("Starting " + asset.name + " over: the server did not resume it.");
            if (!startOver(validatorOf(*reply))) return stop(Outcome::Fail, "Cannot restart the partial file: " + osError());
            *have = 0;
            accepted = true;
        } else if (status == 416 && offset > 0) {
            stop(Outcome::Restart, "the server has no such range");
        } else if (status >= 300 && status < 400) {
            stop(Outcome::Fail, "The nightly server sent a redirect, which is refused.");
        } else if (status == 408 || status == 429 || status >= 500) {
            stop(Outcome::Retry, QString("the server answered HTTP %1").arg(status));
        } else {
            stop(Outcome::Fail, QString("The nightly server answered HTTP %1. List the nightlies again.").arg(status));
        }
    };
    auto drain = [&] {
        if (!decided && outcome.kind == Outcome::Done) decide();
        if (!accepted || outcome.kind != Outcome::Done || !reply->isOpen()) return;
        const QByteArray chunk = reply->readAll();
        if (chunk.isEmpty()) return;
        if (chunk.size() > asset.size - *have)
            return stop(Outcome::Corrupt, "The server sent more than the listed size. List the nightlies again.");
        if (!writeAt(fd, chunk, *have)) return stop(Outcome::Fail, "Cannot write the download: " + osError() + ". Free some space, then run it again.");
        *have += chunk.size();
        received += chunk.size();
        stall.start(options.stallMs);
        const QString full = progressed();
        if (!full.isEmpty()) stop(Outcome::Fail, full + " Free some space, then run it again to resume.");
    };
    QObject::connect(reply.data(), &QNetworkReply::metaDataChanged, &loop, drain);
    QObject::connect(reply.data(), &QIODevice::readyRead, &loop, drain);
    QObject::connect(reply.data(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&stall, &QTimer::timeout, &loop, [&] { stop(Outcome::Retry, "no data arrived in time"); });
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] { if (cancelled) stop(Outcome::Cancelled, {}); });
    QObject::connect(&rate, &QTimer::timeout, &loop, [&] {
        if (received < kMinBytesPerSecond * options.rateWindowMs / 1000) stop(Outcome::Retry, "the transfer is too slow");
        received = 0;
    });
    stall.start(options.stallMs);
    rate.start(options.rateWindowMs);
    poll.start(100);
    if (!reply->isFinished()) loop.exec();
    drain();
    if (cancelled) return {Outcome::Cancelled, {}};
    if (outcome.kind != Outcome::Done || *have == asset.size) return outcome;
    return {Outcome::Retry, reply->error() == QNetworkReply::NoError ? QString("the transfer ended early") : reply->errorString()};
}

// The path the listing gives for this file, or an empty string when the build is not one this class accepts.
QString checkBuild(const Nightly &build, const QUrl &base) {
    static const QRegularExpression id(R"(\Anightly-(\d{8})-([0-9a-f]{10})\z)");
    const auto match = id.match(build.id);
    if (!build.complete() || !match.hasMatch()) return "This nightly is incomplete. Pick another one from the list.";
    if (base.scheme() != "https" && !(base.scheme() == "http" && base.host() == "127.0.0.1")) return "Only HTTPS downloads are allowed.";
    const QString stem = "darling-" + match.captured(1) + "-" + match.captured(2) + "-";
    const QStringList names{stem + "macho.tar.xz", build.host.name == stem + "host-arm64.tar.xz" ? build.host.name : stem + "host-x86_64.tar.xz",
                            stem + "SHA256SUMS"};
    const NightlyAsset *assets[] = {&build.macho, &build.host, &build.sums};
    for (int i = 0; i < 3; ++i) {
        QUrl url = base;
        url.setPath(base.path() + "/nightly/" + match.captured(1) + "/" + names[i]);
        const qint64 largest = i == 2 ? 64 * 1024 : Nightlies::kMaxArchiveBytes;
        if (assets[i]->name != names[i] || assets[i]->url != url || assets[i]->size < 1 || assets[i]->size > largest)
            return "Unexpected file name, size or address for " + names[i] + ". List the nightlies again.";
    }
    return {};
}
// Deletes what other builds left in root/sub, when no download holds their lock and nothing in it changed lately.
// Returns one line per build removed.
QStringList removeLeftovers(const QString &root, const QString &sub, const QString &ownId) {
    static const QRegularExpression name(R"(\Adarling-(\d{8}-[0-9a-f]{10})-(?:(?:macho|host-x86_64|host-arm64)\.tar\.xz|SHA256SUMS)(?:\.part(?:\.json)?)?\z)");
    QMap<QString, QStringList> builds;
    const QString dir = root + "/" + sub;
    for (const QString &file : QDir(dir).entryList(QDir::Files | QDir::NoSymLinks))
        if (const auto match = name.match(file); match.hasMatch()) builds["nightly-" + match.captured(1)] << file;
    builds.remove(ownId);
    QStringList removed;
    for (auto build = builds.cbegin(); build != builds.cend(); ++build) {
        QString error;
        const SafeFs::Fd lock(SafeFs::lockFile(root, sub + "/" + build.key() + ".lock", 0700, &error));
        if (lock.fd < 0) continue;
        QList<QPair<QString, qint64>> files;
        time_t newest = 0;
        for (const QString &file : build.value()) {
            struct stat info;
            if (::lstat(QFile::encodeName(dir + "/" + file).constData(), &info) != 0) continue;
            files << qMakePair(file, qint64(info.st_size));
            newest = qMax(newest, info.st_mtime);
        }
        if (newest > ::time(nullptr) - time_t(kLeftoverDays) * 86400) continue;
        qint64 freed = 0;
        for (const auto &[file, size] : files) {
            if (SafeFs::removeFile(root, sub + "/" + file, &error)) freed += size;
            else removed << "Cannot remove the old " + dir + "/" + file + ": " + error;
        }
        removed << "Removed the old download of " + build.key() + " from " + dir + ": " + QString::number(freed) + " bytes freed.";
    }
    return removed;
}
}

NightlyDownloader::NightlyDownloader(const Options &options, QObject *parent) : QObject(parent), options(options) {
    if (!this->options.preflight)
        this->options.preflight = [](const QString &path, qint64 needed) { return DiskFloor::error(path, needed); };
}

Result NightlyDownloader::run(const Nightly &build, const QString &dir) {
    auto failed = [&](const QString &why) {
        if (!cancelled) return Result{Status::Failed, why, {}, {}, {}};
        qint64 kept = 0;
        for (const QFileInfo &file : QDir(dir).entryInfoList(QDir::Files | QDir::NoSymLinks)) kept += file.size();
        return Result{Status::Cancelled, "Cancelled. " + QString::number(kept) + " bytes of downloads stay in " + dir + "; run it again to resume.", {}, {}, {}};
    };
    QString error = checkBuild(build, options.baseUrl);
    if (!error.isEmpty()) return failed(error);
    // Everything is reached from the parent, so that the download directory itself is never followed as a symlink.
    const QFileInfo info(QDir::cleanPath(QFileInfo(dir).absoluteFilePath()));
    const QString root = info.path(), sub = info.fileName();
    if (!QDir().mkpath(root) || !SafeFs::ensureDirectory(root, sub, 0700, &error) || !SafeFs::checkPrivateDir(root, sub, &error))
        return failed("Cannot use " + info.filePath() + " for downloads (" + error + "). It must be your own directory with mode 0700.");
    const SafeFs::Fd lock(SafeFs::lockFile(root, sub + "/" + build.id + ".lock", 0700, &error));
    if (lock.fd < 0)
        return failed("Cannot lock the download of " + build.id + " (" + error + "). If it is already being downloaded, wait for that or stop it.");

    for (const QString &line : removeLeftovers(root, sub, build.id)) emit note(line);
    const NightlyAsset *assets[] = {&build.sums, &build.macho, &build.host}; // sums first: the others are checked against it
    qint64 total = 0, needed = 0;
    for (const NightlyAsset *asset : assets) {
        total += asset->size;
        qint64 present = 0;
        for (const char *suffix : {"", ".part"}) {
            const SafeFs::Fd file(SafeFs::openRead(root, sub + "/" + asset->name + suffix, &present, &error));
            if (file.fd >= 0) break;
            present = 0;
        }
        needed += asset->size - qBound<qint64>(0, present, asset->size);
    }
    error = options.preflight(info.filePath(), needed);
    if (!error.isEmpty()) return failed(error + " Free some space, then run it again.");

    QNetworkAccessManager network;
    QByteArray sums;
    qint64 before = 0;
    for (const NightlyAsset *asset : assets) {
        const QString name = sub + "/" + asset->name, part = name + ".part", sidecar = part + ".json";
        QByteArray sha256;
        if (asset != &build.sums) {
            const QRegularExpression row("^([0-9a-f]{64}) [ *]" + QRegularExpression::escape(asset->name) + "$",
                                         QRegularExpression::MultilineOption);
            auto matches = row.globalMatch(QString::fromUtf8(sums));
            if (matches.hasNext()) sha256 = matches.next().captured(1).toLatin1();
            if (sha256.isEmpty() || matches.hasNext())
                return failed("SHA256SUMS does not list " + asset->name + " exactly once. Pick another nightly.");
        }
        qint64 size = 0;
        const SafeFs::Fd existing(SafeFs::openRead(root, name, &size, &error));
        const bool complete = existing.fd >= 0 && size == asset->size && digestError(existing.fd, *asset, sha256, cancelled).isEmpty();
        if (cancelled) return failed({});
        if (!complete) {
            qint64 have = 0;
            const SafeFs::Fd file(SafeFs::openWrite(root, part, 0600, 0700, true, &have, &error));
            if (file.fd < 0) return failed(error + ". Remove " + info.filePath() + "/" + asset->name + ".part, then run it again.");
            const QJsonObject identity{{"url", asset->url.toString()}, {"size", asset->size}, {"md5", QString::fromLatin1(asset->md5)}};
            QByteArray saved, etag;
            bool exists = false;
            if (SafeFs::readFile(root, sidecar, 64 * 1024, &saved, &exists, &error) && exists) {
                QJsonObject object = QJsonDocument::fromJson(saved).object();
                const QByteArray value = object.take("etag").toString().toLatin1(); // or Last-Modified
                if (object == identity && !value.startsWith("W/")) etag = value;
            }
            qint64 checkAt = have + options.floorEveryBytes; // when the disk floor is asked again
            auto startOver = [&](const QByteArray &newEtag) {
                if (::ftruncate(file.fd, 0) != 0) return false;
                checkAt = options.floorEveryBytes;
                etag = newEtag;
                QJsonObject object = identity;
                object["etag"] = QString::fromLatin1(etag);
                return SafeFs::writeFile(root, sidecar, QJsonDocument(object).toJson(), 0600, 0700, true, &error);
            };
            auto discard = [&] { SafeFs::removeFile(root, part, &error); SafeFs::removeFile(root, sidecar, &error); };
            auto progressed = [&] {
                emit progress(before + have, total);
                if (have < checkAt) return QString();
                checkAt = have + options.floorEveryBytes;
                return options.preflight(info.filePath(), asset->size - have);
            };
            for (int attempt = 0; have != asset->size;) {
                if (cancelled) return failed({});
                if (have > 0 && (have > asset->size || etag.isEmpty())) {
                    emit note("Starting " + asset->name + " over: the partial file cannot be matched to the server's file.");
                    if (!startOver({})) return failed("Cannot restart the partial file of " + asset->name + ": " + osError());
                    have = 0;
                }
                const Outcome outcome = transfer(network, *asset, file.fd, &have, etag, options, cancelled, startOver,
                                                 progressed,
                                                 [&](const QString &text) { emit note(text); });
                if (outcome.kind == Outcome::Done) break;
                if (outcome.kind == Outcome::Cancelled) return failed({});
                if (outcome.kind == Outcome::Fail) return failed(outcome.why);
                if (outcome.kind == Outcome::Corrupt) { discard(); return failed(outcome.why); }
                if (outcome.kind == Outcome::Restart) {
                    emit note("Starting " + asset->name + " over: " + outcome.why + ".");
                    if (!startOver({})) return failed("Cannot restart the partial file of " + asset->name + ": " + osError());
                    have = 0;
                    continue;
                }
                if (attempt >= options.retries)
                    return failed("Download of " + asset->name + " failed: " + outcome.why + ". Check the network and run it again to resume.");
                emit note("Retrying " + asset->name + ": " + outcome.why + ".");
                QEventLoop loop;
                QTimer timer, poll;
                QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
                QObject::connect(&poll, &QTimer::timeout, &loop, [&] { if (cancelled) loop.quit(); });
                timer.start(options.backoffMs << qMin(attempt++, 10));
                poll.start(100);
                loop.exec();
            }
            const QString wrong = digestError(file.fd, *asset, sha256, cancelled);
            if (cancelled) return failed({});
            if (!wrong.isEmpty()) {
                discard();
                return failed("The download of " + asset->name + " is damaged or has changed: " + wrong
                              + ". The partial file was removed; list the nightlies and run it again.");
            }
            if (::fsync(file.fd) != 0 || !SafeFs::renameInDir(root, sub, asset->name + ".part", asset->name, &error))
                return failed("Cannot finish " + asset->name + ": " + (error.isEmpty() ? osError() : error));
        }
        SafeFs::removeFile(root, sidecar, &error);
        if (asset == &build.sums) {
            bool exists = false;
            if (!SafeFs::readFile(root, name, asset->size, &sums, &exists, &error) || !exists)
                return failed("Cannot read " + asset->name + ": " + error);
        }
        before += asset->size;
        emit progress(before, total);
    }
    const QString base = info.filePath() + "/";
    return {Status::Complete, {}, base + build.macho.name, base + build.host.name, base + build.sums.name};
}
