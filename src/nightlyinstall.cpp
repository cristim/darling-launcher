// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlyinstall.h"
#include "discovery.h"
#include "diskfloor.h"
#include "log.h"
#include "manifest.h"
#include "nightlydownload.h"
#include "nightlyruntime.h"
#include "nightlystore.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
using namespace LauncherReleases;
namespace LauncherNightly {
static QString run(const Request &request, const DiskCheck &diskFloor, const Cancelled &cancelled, Result *result) {
    static const QRegularExpression name(R"(\Adarling-(\d{8})-([0-9a-f]{10})-(macho|host-x86_64|host-arm64)\.tar\.xz\z)");
    const QString hostRole = request.arch == "x86_64" ? "host-x86_64" : request.arch == "aarch64" ? "host-arm64" : QString();
    if (hostRole.isEmpty()) return "nightlies have no host archive for " + request.arch;
    const QStringList sources{request.macho, request.host}, roles{"macho", hostRole};
    QStringList names;
    QString build;
    qint64 compressed = 0;
    for (int i = 0; i < 2; ++i) {
        const QFileInfo info(sources[i]);
        const auto match = name.match(info.fileName());
        if (!match.hasMatch() || match.captured(3) != roles[i]) return info.fileName() + " is not a nightly " + roles[i] + " archive name";
        const QString thisBuild = match.captured(1) + "-" + match.captured(2);
        if (i && thisBuild != build) return "the archives are from different builds: " + build + " and " + thisBuild;
        build = thisBuild;
        names << info.fileName();
        compressed += info.size();
    }
    if (Nightlies::tooOld(QDate::fromString(build.section('-', 0, 0), "yyyyMMdd"))) return "nightly " + build + " " + Nightlies::kTooOld;
    const QString runtimes = request.dataRoot + "/runtimes", id = "nightly-" + build;
    if (!QDir().mkpath(runtimes)) return "cannot create " + runtimes;
    RuntimesLock lock;
    QString error = lockRuntimes(runtimes, "nightly " + build, lock);
    if (!error.isEmpty()) return error;
    const QString target = runtimes + "/" + id;
    if (QFileInfo::exists(target)) return target + " already exists";
    // Asked again by publish; asked here so that a full store is refused before anything is unpacked.
    error = NightlyStore::limitError(request.dataRoot);
    if (!error.isEmpty()) return error;
    error = diskFloor(runtimes, compressed);
    if (!error.isEmpty()) return error;
    const QTemporaryDir privateDir(runtimes + "/.archive-XXXXXX");
    if (!privateDir.isValid()) return "cannot create a private folder in " + runtimes + ": " + privateDir.errorString();

    const QString sumsCopy = privateDir.filePath("SHA256SUMS");
    copyAndHash(request.sums, sumsCopy, &error, cancelled, 64 * 1024);
    if (!error.isEmpty()) return error;
    QFile sums(sumsCopy);
    if (!sums.open(QIODevice::ReadOnly)) return "cannot read " + request.sums;
    static const QRegularExpression row(R"(\A([0-9a-f]{64}) [ *]([^/]+)\z)");
    QHash<QString, QString> digests;
    for (const QString &line : QString::fromUtf8(sums.readAll()).split('\n', Qt::SkipEmptyParts)) {
        const auto match = row.match(line);
        if (!match.hasMatch()) return "unparsable line in " + request.sums + ": " + line.left(200);
        if (digests.contains(match.captured(2))) return request.sums + " lists " + match.captured(2) + " twice";
        digests.insert(match.captured(2), match.captured(1));
    }

    QStringList copies, hashes;
    QList<QStringList> listings;
    QJsonArray archives;
    for (int i = 0; i < 2; ++i) {
        if (!digests.contains(names[i])) return request.sums + " does not list " + names[i];
        copies << privateDir.filePath(names[i]);
        const QString actual = copyAndHash(sources[i], copies[i], &error, cancelled, request.maxArchive);
        if (!error.isEmpty()) return error;
        if (actual != digests.value(names[i])) return "SHA-256 mismatch for " + sources[i] + ": expected " + digests.value(names[i]) + ", got " + actual;
        archives.append(QJsonObject{{"file", names[i]}, {"sha256", actual}, {"bytes", QFileInfo(copies[i]).size()}});
    }
    for (int i = 0; i < 2; ++i) {
        QProcess list;
        list.setProcessEnvironment(tarEnvironment());
        list.start("tar", {"-J", "--quoting-style=escape", "--numeric-owner", "-tvf", copies[i]});
        QByteArray listing;
        error = finish(list, 600000, cancelled, &listing);
        if (!error.isEmpty()) return "cannot list " + names[i] + ": " + error;
        listings << QString::fromUtf8(listing).split('\n');
    }
    qint64 bytes = 0;
    error = vetArchives(nightlyLayout(), listings, &bytes, cancelled);
    if (!error.isEmpty()) return error;
    if (bytes > request.maxUnpacked) return "archives unpack to " + QString::number(bytes) + " bytes, more than the limit of " + QString::number(request.maxUnpacked);
    error = diskFloor(runtimes, bytes);
    if (!error.isEmpty()) return error;

    const QString staging = target + ".partial";
    const QString taken = "cannot create " + staging + ": another install of nightly " + build + " is running, or an earlier one left it behind";
    if (QFileInfo::exists(staging) || QFileInfo(staging).isSymLink()) return taken;
    // Written first: only a partial tree with this marker beside it is deleted by a later install.
    const QString marker = staging + ".made";  // an empty folder, so that rmdir is all it takes to drop it
    if (!QDir().mkdir(marker) && !QFileInfo(marker).isDir()) return "cannot create " + marker;
    if (!QDir().mkdir(staging)) return taken;
    const QString manifest = id + ".manifest", pending = manifest + ".new";
    auto abandon = [&](const QString &reason) {
        QFile::remove(runtimes + "/" + pending);
        if (!removeStaging(staging)) return reason + "; cannot remove " + staging + ", remove it by hand";
        QDir().rmdir(marker);
        return reason;
    };
    for (const QString &copy : copies) {
        // No slack: the vetted listing names every byte, so anything more stops the unpacking.
        error = extractInto({"-J", "-xf", copy}, staging, bytes, cancelled);
        if (!error.isEmpty()) return abandon(error);
    }
    // The vetted listing lets these paths carry a special bit and nothing lies on a symlink on the way to them.
    for (const QString &path : nightlyLayout().specialBits.keys()) {
        const QByteArray file = QFile::encodeName(staging + "/" + path);
        struct stat info;
        if (lstat(file.constData(), &info) != 0 || S_ISLNK(info.st_mode)) continue;
        if (chmod(file.constData(), info.st_mode & 0777) != 0) return abandon("cannot clear the special bits of " + path);
    }
    error = extractedTreeError(staging, cancelled, nightlyLayout());
    if (!error.isEmpty()) return abandon(error);
    // Before publish, so that no nightly appears without it. Outside the runtime, and kept when that is removed.
    QElapsedTimer hashing;
    hashing.start();
    QCryptographicHash digest(QCryptographicHash::Sha256);
    const auto scan = [&](const Manifest::Sink &add) {
        QVector<Manifest::Problem> problems;
        const auto take = [&](const Manifest::Entry &e) {
            digest.addData(Manifest::shipped(e));
            return !cancelled() && add(e);
        };
        return Manifest::scan(staging + "/opt/darling/libexec/darling", {}, take, &problems, &error);
    };
    if (!Manifest::save(runtimes, pending, scan, &error)) return abandon(cancelled() ? "Cancelled" : "cannot write the file manifest: " + error);
    QJsonObject programs;
    if (!NightlyRuntime::hashPrograms(staging, &programs, &error)) return abandon("cannot hash the programs: " + error);
    for (auto it = programs.constBegin(); it != programs.constEnd(); ++it)
        if (it.value().toString().isEmpty()) return abandon("opt/darling/bin/" + it.key() + " is not a regular file, so no start would accept it");
    LauncherLog::write("runtime", QString("hashed the files of %1 in %2 ms").arg(id).arg(hashing.elapsed()));
    const QJsonObject receipt{{"schema", 1}, {"date", build.section('-', 0, 0)}, {"commit", build.section('-', 1)}, {"arch", request.arch}, {"signed", false},
                              {"manifest_sha256", QString::fromLatin1(digest.result().toHex())}, {"programs", programs},
                              {"unpacked_bytes", bytes}, {"installed", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"archives", archives}};
    QSaveFile file(staging + "/nightly-receipt.json");
    const QByteArray json = QJsonDocument(receipt).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(json) != json.size() || !file.commit()) return abandon("cannot write the receipt: " + file.errorString());
    if (cancelled()) return abandon("Cancelled");
    if (!syncFilesystem(staging)) return abandon("cannot write " + staging + " to disk");
    // A manifest kept from an earlier install of this id stays until this one is published: it describes the same
    // shipped files, so a crash in between leaves a nightly that can still be checked.
    const bool kept = QFileInfo(runtimes + "/" + manifest).isFile();
    // By path, as publish does: runtimes may be a link to another disk.
    const auto place = [&] {
        if (::rename(QFile::encodeName(runtimes + "/" + pending).constData(), QFile::encodeName(runtimes + "/" + manifest).constData()) != 0) {
            error = QString::fromLocal8Bit(strerror(errno));
            return false;
        }
        const int folder = ::open(QFile::encodeName(runtimes).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const bool synced = folder >= 0 && ::fsync(folder) == 0;
        if (!synced) error = QString::fromLocal8Bit(strerror(errno));
        if (folder >= 0) ::close(folder);
        return synced;
    };
    if (!kept && !place()) return abandon("cannot write the file manifest: " + error);
    error = NightlyStore::publish(request.dataRoot, staging, id);
    if (!error.isEmpty()) return abandon(error);
    if (kept && !place()) LauncherLog::write("runtime", "the manifest of the earlier install of " + id + " stays: " + error);
    QDir().rmdir(marker);
    result->id = id;
    result->runtime = target;
    return {};
}
Result install(const Request &request, const DiskCheck &diskFloor) {
    bool wasCancelled = false;  // latched, as in installArchive
    const Cancelled latched = [&] { return wasCancelled = wasCancelled || (request.cancelled && request.cancelled()); };
    Result result;
    result.error = latched() ? QString("Cancelled") : run(request, diskFloor, latched, &result);
    result.status = result.error.isEmpty() ? InstallStatus::Installed : (wasCancelled ? InstallStatus::Cancelled : InstallStatus::Failed);
    return result;
}
}
static std::atomic<bool> interrupted{false};
// Downloads the files of nightly id and names them in request. Empty on success, else why, with the --json code.
static QString download(const QString &id, const QUrl &bucket, LauncherNightly::Request *request, QString *code, QTextStream &err) {
    QList<Nightly> builds;
    QString error;
    *code = "refused";
    if (Nightlies::tooOld(QDate::fromString(id.section('-', 1, 1), "yyyyMMdd"))) return id + " " + Nightlies::kTooOld;
    *code = "source-unavailable";
    if (!Nightlies::list(request->arch == "aarch64" ? QString("arm64") : request->arch, &builds, &error, bucket)) return error;
    *code = "refused";
    const auto build = std::find_if(builds.cbegin(), builds.cend(), [&](const Nightly &n) { return n.id == id; });
    if (build == builds.cend()) return "there is no nightly " + id + "; see `nightly list`";
    // What install would refuse is refused before the download.
    const QString target = request->dataRoot + "/runtimes/" + id;
    if (QFileInfo::exists(target)) return target + " already exists";
    error = NightlyStore::limitError(request->dataRoot);
    if (!error.isEmpty()) return error;
    NightlyDownloader::Options options;
    options.baseUrl = bucket;
    NightlyDownloader downloader(options);
    int shown = -1;
    QObject::connect(&downloader, &NightlyDownloader::note, [&](const QString &text) { err << text << Qt::endl; });
    QObject::connect(&downloader, &NightlyDownloader::progress, [&](qint64 done, qint64 total) {
        const int tenth = int(done * 10 / total);
        if (tenth > shown) err << "downloaded " << (shown = tenth) * 10 << "%" << Qt::endl;
    });
    QTimer poll; // fires inside the downloader's event loops
    QObject::connect(&poll, &QTimer::timeout, [&] { if (interrupted) downloader.cancel(); });
    poll.start(100);
    if (interrupted) downloader.cancel();
    const auto got = downloader.run(*build, request->dataRoot + "/downloads");
    *code = got.status == NightlyDownloader::Status::Cancelled ? "cancelled" : "download-failed";
    request->macho = got.macho;
    request->host = got.host;
    request->sums = got.sums;
    return got.error;
}
int nightlyInstallMain(const QStringList &args, QTextStream &out, QTextStream &err, const QUrl &bucket) {
    const bool json = args.contains("--json");
    QStringList pairs = args;
    pairs.removeOne("--json");
    LauncherNightly::Request request;
    const QString id = pairs.size() == 1 && !pairs[0].startsWith('-') ? pairs[0] : QString();
    const QHash<QString, QString *> options{{"--macho", &request.macho}, {"--host", &request.host}, {"--sums", &request.sums}};
    for (qsizetype i = 0; id.isEmpty() && i < pairs.size(); i += 2) {
        QString *value = options.value(pairs[i]);
        if (!value || !value->isEmpty() || i + 1 >= pairs.size()) break;
        *value = pairs[i + 1];
    }
    if (id.isEmpty() && (pairs.size() != 6 || request.macho.isEmpty() || request.host.isEmpty() || request.sums.isEmpty()))
        return NightlyCli::finish(json, 2, "invalid-input", NIGHTLY_INSTALL_USAGE, {}, out, err);
    static const QRegularExpression wellFormed(R"(\Anightly-\d{8}-[0-9a-f]{10}\z)");
    if (!id.isEmpty() && !wellFormed.match(id).hasMatch())
        return NightlyCli::finish(json, 2, "invalid-input", "not a nightly id: " + id + "\n" NIGHTLY_INSTALL_USAGE, {}, out, err);
    request.dataRoot = LauncherDiscovery::dataRoot();
    interrupted = false;
    request.cancelled = [] { return interrupted.load(); };
    // A clean cancel, so that the partial tree is removed now and not by the next install.
    const auto previousInt = std::signal(SIGINT, [](int) { interrupted = true; });
    const auto previousTerm = std::signal(SIGTERM, [](int) { interrupted = true; });
    if (!json) err << UNSIGNED_NOTICE << Qt::endl;
    QString code, error;
    if (!id.isEmpty()) error = download(id, bucket, &request, &code, err);
    LauncherNightly::Result result;
    if (error.isEmpty()) {
        result = LauncherNightly::install(request, [](const QString &path, qint64 needed) { return DiskFloor::error(path, needed); });
        code = result.status == InstallStatus::Cancelled ? "cancelled" : "refused";
        error = result.error;
        if (!id.isEmpty() && !error.isEmpty()) error += "; the downloaded files stay in " + QFileInfo(request.macho).path();
    }
    std::signal(SIGINT, previousInt);
    std::signal(SIGTERM, previousTerm);
    if (result.status != InstallStatus::Installed) return NightlyCli::finish(json, 3, code, error, {}, out, err);
    if (!id.isEmpty())
        for (const QString &file : {request.macho, request.host, request.sums})
            if (!QFile::remove(file)) err << "note: cannot remove the downloaded " << file << Qt::endl;
    if (!json) out << "installed " << result.runtime << "\n";
    return NightlyCli::finish(json, 0, {}, {}, {{"id", result.id}, {"runtime", result.runtime}, {"signed", false}}, out, err);
}
