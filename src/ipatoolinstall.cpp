// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipatoolinstall.h"
#include "core.h"
#include "diskfloor.h"
#include "releases.h"
#include "safefs.h"
#include <QDir>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSysInfo>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
const QString kRelease = "2.8.3";
QString folder(const QString &dataRoot) { return dataRoot + "/tools/ipatool-" + kRelease; }

// Folders an install left when the launcher died. A younger one may be that of a second launcher.
void removeLeftovers(const QString &tools) {
    const SafeFs::Fd dir(::open(QFile::encodeName(tools).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    QList<QByteArray> names;
    if (dir.fd < 0 || !SafeFs::listDir(dir.fd, &names)) return;
    for (const QByteArray &name : names) {
        struct stat info;
        if (!name.startsWith(".ipatool-") || ::fstatat(dir.fd, name.constData(), &info, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || ::time(nullptr) - info.st_mtime < 24 * 3600) continue;
        QString ignored; // the next start tries again
        SafeFs::removeTree(dir.fd, name.constData(), &ignored);
    }
}
}

namespace IpaToolInstall {
QString arch() {
    const QString cpu = QSysInfo::currentCpuArchitecture();
    return cpu == "x86_64" ? "amd64" : cpu == "arm64" ? "arm64" : QString();
}

QByteArray pinnedSha256(const QString &arch) {
    if (arch == "amd64") return "93ba17493f20b9dbd49c1a421801714bda6200af2b0ff38a4d3f22c322431f40";
    if (arch == "arm64") return "fcc8ba26eb4c41f7c96a457fa1812e41dc102288567843fda0a2fed46c746f33";
    return {};
}

QString toolPath(const QString &dataRoot) { return folder(dataRoot) + "/ipatool"; }
Installer::Installer(const Options &o, QObject *parent) : QObject(parent), options(o), network(new QNetworkAccessManager(this)) {
    if (options.sha256.isEmpty()) options.sha256 = pinnedSha256(options.arch);
    if (!options.diskCheck) options.diskCheck = [](const QString &path, qint64 needed) { return DiskFloor::error(path, needed); };
    stall.setSingleShot(true);
    connect(&stall, &QTimer::timeout, this, [this] {
        stopped = "Fetching ipatool stopped making progress.";
        if (reply) reply->abort();
        else if (tar) tar->kill();
    });
}

Installer::~Installer() { cancel(); }
bool Installer::start(QString *error) {
    if (staging) return fail(error, "ipatool is already being fetched.");
    if (options.arch != "amd64" && options.arch != "arm64") return fail(error, "ipatool has no build for this processor: unsupported.");
    const QString tools = options.dataRoot + "/tools";
    removeLeftovers(tools);
    const qint64 needed = options.maxBytes + options.maxUnpackedBytes;
    if (const QString why = options.diskCheck(tools, needed); !why.isEmpty()) return fail(error, why);
    if (!QDir().mkpath(tools)) return fail(error, "Cannot create " + tools);
    staging = std::make_unique<QTemporaryDir>(tools + "/.ipatool-XXXXXX"); // 0700
    file.setFileName(staging->filePath("archive.tar.gz"));
    const auto refuse = [&](const QString &why) {
        cancel();
        return fail(error, why);
    };
    QUrl url = options.releaseUrl;
    url.setPath(url.path() + "/ipatool-" + kRelease + "-linux-" + options.arch + ".tar.gz");
    if (!staging->isValid() || !file.open(QIODevice::WriteOnly)) return refuse("Cannot write below " + tools);
    if (!allowed(url, url.host())) return refuse("Only HTTPS downloads are allowed.");
    hash.reset();
    redirected = false;
    stopped.clear();
    get(url);
    return true;
}

bool Installer::allowed(const QUrl &url, const QString &host) const {
    if (url.host() != host) return false;
    // http only when the release itself is served by this machine, which only a test does.
    return url.scheme() == "https" || (url.scheme() == "http" && host == "127.0.0.1" && options.releaseUrl.host() == host);
}

void Installer::get(const QUrl &url) {
    QNetworkRequest request(url);
    // Followed by hand, to see where it leads first.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    reply = network->get(request);
    reply->setReadBufferSize(1 << 20);
    connect(reply.data(), &QNetworkReply::readyRead, this, &Installer::receive);
    connect(reply.data(), &QNetworkReply::finished, this, &Installer::downloaded);
    stall.start(options.stallMs);
}

void Installer::receive() {
    if (!reply || !stopped.isEmpty() || !reply->isOpen()) return;
    const QByteArray data = reply->readAll();
    if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) return;
    stall.start(options.stallMs);
    if (file.size() + data.size() > options.maxBytes) stopped = "The ipatool download is too large.";
    else if (file.write(data) != data.size()) stopped = "Cannot write the download: " + file.errorString();
    else hash.addData(data);
    if (!stopped.isEmpty()) reply->abort();
}

void Installer::downloaded() {
    if (!reply) return;
    const QNetworkReply *current = reply;
    receive();
    if (reply != current) return; // abort() ran this function already
    stall.stop();
    QNetworkReply *done = std::exchange(reply, {}).data();
    done->deleteLater();
    if (!stopped.isEmpty()) return finish(stopped);
    const int status = done->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 300 && status < 400) {
        const QUrl next = done->url().resolved(QUrl::fromEncoded(done->rawHeader("Location")));
        if (redirected || !allowed(next, options.redirectHost))
            return finish("The download was sent on by a redirect that is refused.");
        redirected = true;
        return get(next);
    }
    if (done->error() != QNetworkReply::NoError || status != 200) return finish("Cannot download ipatool: " + done->errorString());
    if (!file.flush()) return finish("Cannot write the download: " + file.errorString());
    file.close();
    if (hash.result().toHex() != options.sha256) return finish("The ipatool download has the wrong SHA-256 and was discarded.");
    unpack();
}

void Installer::unpack() {
    const QString archive = file.fileName();
    file.setFileName(staging->filePath("ipatool"));
    if (!file.open(QIODevice::WriteOnly)) return finish("Cannot write " + file.fileName());
    tar = std::make_unique<QProcess>();
    tar->setProcessEnvironment(LauncherReleases::tarEnvironment());
    tar->setStandardErrorFile(QProcess::nullDevice());
    const auto drain = [this] {
        const QByteArray data = tar->readAllStandardOutput();
        if (data.isEmpty() || !stopped.isEmpty()) return;
        stall.start(options.stallMs);
        if (file.size() + data.size() > options.maxUnpackedBytes || file.write(data) != data.size()) {
            stopped = "Cannot unpack ipatool: too large, or the disk is full.";
            tar->kill();
        }
    };
    connect(tar.get(), &QProcess::readyReadStandardOutput, this, drain);
    connect(tar.get(), &QProcess::finished, this, [this, drain] { drain(); unpacked(); });
    connect(tar.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) finish("Cannot start tar.");
    });
    stall.start(options.stallMs);
    // To stdout: tar creates nothing, and only this member is read, under a name chosen here.
    tar->start("tar", {"-xzOf", archive, "--", "bin/ipatool-" + kRelease + "-linux-" + options.arch});
}

void Installer::unpacked() {
    stall.stop();
    if (!stopped.isEmpty()) return finish(stopped);
    if (tar->exitStatus() != QProcess::NormalExit || tar->exitCode() != 0 || file.size() == 0)
        return finish("The ipatool archive cannot be unpacked.");
    if (!file.flush() || ::fchmod(file.handle(), 0755) != 0 || ::fsync(file.handle()) != 0) return finish("Cannot write ipatool to disk.");
    file.close();
    const QByteArray to = QFile::encodeName(folder(options.dataRoot));
    if ((::mkdir(to.constData(), 0700) != 0 && errno != EEXIST) || ::chmod(to.constData(), 0700) != 0
        || ::rename(QFile::encodeName(file.fileName()).constData(), QFile::encodeName(toolPath(options.dataRoot)).constData()) != 0) {
        const QString why = QString::fromLocal8Bit(strerror(errno));
        ::rmdir(to.constData()); // fails unless empty
        return finish("Cannot put ipatool in place: " + why);
    }
    finish({});
}

void Installer::cancel() {
    stall.stop();
    if (reply) {
        reply->disconnect(this);
        reply->abort();
        std::exchange(reply, {})->deleteLater();
    }
    if (tar) {
        tar->disconnect(this);
        tar->kill();
        tar->waitForFinished(5000);
        tar.release()->deleteLater(); // this may run inside one of its signals
    }
    file.close();
    if (!staging) return;
    staging.reset(); // removes it
    QDir().rmdir(options.dataRoot + "/tools"); // only when empty
}

void Installer::finish(QString error) {
    cancel();
    emit finished(error); // last: a receiver may start again
}
}
