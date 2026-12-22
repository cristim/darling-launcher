// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlies.h"
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrlQuery>
#include <algorithm>
#include <cmath>

const char *const Nightlies::kBucketUrl = "https://objectstorage.eu-frankfurt-1.oraclecloud.com/n/frkl6trjljgg/b/darlinghq/o";

namespace {
constexpr int kMaxPageBytes = 1 << 20, kMaxPages = 20;
constexpr qint64 kMaxSumsBytes = 64 * 1024;

bool fail(QString *error, const QString &why) { *error = why; return false; }

bool fetch(QNetworkAccessManager &manager, const QUrl &url, int timeoutMs, QByteArray *body, QString *error) {
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    QScopedPointer<QNetworkReply> reply(manager.get(request));
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool timedOut = false, tooLarge = false;
    QObject::connect(&timer, &QTimer::timeout, &loop, [&] { timedOut = true; reply->abort(); });
    QObject::connect(reply.data(), &QNetworkReply::readyRead, &loop, [&] {
        body->append(reply->readAll());
        if (body->size() > kMaxPageBytes) { tooLarge = true; reply->abort(); }
    });
    QObject::connect(reply.data(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    if (!reply->isFinished()) loop.exec();
    if (timedOut) return fail(error, "Timed out reading the nightly list");
    if (tooLarge) return fail(error, "The nightly list response is too large");
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 300 && status < 400) return fail(error, "The nightly server sent a redirect, which is refused");
    if (status && status != 200) return fail(error, QString("The nightly server answered HTTP %1").arg(status));
    if (reply->error() != QNetworkReply::NoError) return fail(error, "Cannot reach the nightly server: " + reply->errorString());
    body->append(reply->readAll());
    return body->size() <= kMaxPageBytes || fail(error, "The nightly list response is too large");
}

// Names that are not build files are counted and skipped. A build file with bad metadata counts as missing.
bool addObject(const QJsonObject &object, const QUrl &baseUrl, const QString &arch, QMap<QString, Nightly> *builds, QSet<QString> *seen, int *unknown, QString *error) {
    static const QRegularExpression pattern(QRegularExpression::anchoredPattern(
        R"(nightly/(\d{8})/(darling-\1-([0-9a-f]{10})-(macho\.tar\.xz|host-x86_64\.tar\.xz|host-arm64\.tar\.xz|SHA256SUMS)))"));
    static const QRegularExpression md5Pattern(QRegularExpression::anchoredPattern("[A-Za-z0-9+/]{22}=="));
    const QString name = object["name"].toString();
    const QRegularExpressionMatch match = pattern.match(name);
    const QDate date = QDate::fromString(match.captured(1), "yyyyMMdd");
    if (!match.hasMatch() || !date.isValid()) {
        if (name != "nightly/README.md") ++*unknown; // the bucket's one known extra
        return true;
    }
    const QString kind = match.captured(4);
    if (seen->contains(name)) return fail(error, "Malformed nightly list: duplicate entry " + name);
    seen->insert(name);

    const QString id = "nightly-" + match.captured(1) + "-" + match.captured(3);
    Nightly &build = (*builds)[id];
    build.id = id;
    build.sha = match.captured(3);
    build.date = date;
    NightlyAsset *asset = kind == "macho.tar.xz" ? &build.macho : kind == "SHA256SUMS" ? &build.sums
                        : kind == "host-" + arch + ".tar.xz" ? &build.host : nullptr;
    const double size = object["size"].toDouble(-1);
    const QDateTime modified = QDateTime::fromString(object["timeModified"].toString(), Qt::ISODateWithMs);
    const QJsonValue md5 = object["md5"];
    const bool tooBig = size > (kind == "SHA256SUMS" ? kMaxSumsBytes : Nightlies::kMaxArchiveBytes);
    const QString problem = size < 1 || size != std::floor(size) ? "bad size" : tooBig ? "over the size limit"
        : !modified.isValid() ? "bad timeModified"
        : !(md5.isUndefined() || md5.isNull() || md5Pattern.match(md5.toString()).hasMatch()) ? "bad md5" : "";
    if (!asset) return true; // the other architecture's archive
    if (!problem.isEmpty()) {
        build.problems[asset == &build.macho ? "macho" : asset == &build.sums ? "sha256sums" : "host"] = problem;
        return true;
    }
    if (!build.modified.isValid() || modified > build.modified) build.modified = modified;
    QUrl url = baseUrl;
    url.setPath(baseUrl.path() + "/" + name);
    *asset = {match.captured(2), url, qint64(size), md5.toString().toLatin1()};
    return true;
}
}

bool Nightlies::list(const QString &arch, QList<Nightly> *out, QString *error, const QUrl &baseUrl, int timeoutMs, int *unrecognised) {
    out->clear();
    if (arch != "x86_64" && arch != "arm64") return fail(error, "darlinghq publishes no nightly for this machine's architecture");
    QNetworkAccessManager manager;
    QDeadlineTimer deadline(timeoutMs);
    QMap<QString, Nightly> builds;
    QSet<QString> seen;
    QString start;
    int unknown = 0;
    // Names sort oldest first, so the newest builds are on the last page: every page is read.
    for (int page = 0; page < kMaxPages; ++page) {
        QUrl url = baseUrl;
        QUrlQuery query{{"prefix", "nightly/"}, {"fields", "name,size,timeModified,md5"}};
        if (!start.isEmpty()) query.addQueryItem("start", QString::fromLatin1(QUrl::toPercentEncoding(start)));
        url.setQuery(query);
        QByteArray body;
        if (!fetch(manager, url, int(deadline.remainingTime()), &body, error)) return false;
        const QJsonObject root = QJsonDocument::fromJson(body).object();
        if (!root["objects"].isArray()) return fail(error, "Malformed nightly list: not the expected JSON");
        for (const QJsonValue &object : root["objects"].toArray())
            if (!addObject(object.toObject(), baseUrl, arch, &builds, &seen, &unknown, error)) return false;
        const QJsonValue next = root["nextStartWith"];
        if (next.isUndefined() || next.isNull()) {
            if (builds.isEmpty() && unknown)
                return fail(error, QString("No nightly build recognised among %1 unexpected object names").arg(unknown));
            if (unrecognised) *unrecognised = unknown;
            *out = builds.values();
            std::sort(out->begin(), out->end(), [](const Nightly &a, const Nightly &b) {
                return a.date != b.date ? a.date > b.date : a.modified > b.modified;
            });
            return true;
        }
        if (next.toString().size() > 1024 || next.toString() <= start) return fail(error, "Malformed nightly list: bad nextStartWith");
        start = next.toString();
    }
    return fail(error, "The nightly list has too many pages");
}
