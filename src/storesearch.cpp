// SPDX-License-Identifier: GPL-3.0-or-later
#include "storesearch.h"
#include "core.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <cmath>

namespace {
using LauncherCore::fail;
constexpr int kMaxTermChars = 200, kMaxLimit = 200;
constexpr double kMaxExactInteger = 9007199254740992.0; // 2^53: larger JSON numbers are not exact

bool validBundleId(const QString &bundleId) {
    static const QRegularExpression pattern(R"(\A[A-Za-z0-9][A-Za-z0-9._-]{0,254}\z)");
    return pattern.match(bundleId).hasMatch();
}

// The Mac version of an app for iPad and Mac is of kind "software" too and names this device. Apple does not document it.
bool runsOnMac(const QJsonValue &devices) {
    bool found = false;
    for (const QJsonValue &device : devices.toArray()) { // empty when this is no array
        if (!device.isString()) return false;
        found = found || device.toString() == "MacDesktop-MacDesktop";
    }
    return found;
}

// Values are encoded here because QUrlQuery leaves '+' as it is, which a server reads as a space.
bool serviceUrl(const QUrl &base, const QString &path, const QList<QPair<QString, QString>> &items, const QString &country,
                QUrl *out, QString *error) {
    static const QRegularExpression twoLetters(R"(\A[A-Za-z]{2}\z)");
    if (!twoLetters.match(country).hasMatch()) return fail(error, "The store country must be two letters, such as us or de.");
    QByteArray query;
    for (const auto &[key, value] : items) query += key.toLatin1() + '=' + QUrl::toPercentEncoding(value) + '&';
    query += "country=" + country.toLower().toLatin1();
    QUrl url = base;
    url.setPath(base.path() + path);
    url.setQuery(QString::fromLatin1(query), QUrl::StrictMode);
    *out = url;
    return true;
}
}

namespace StoreSearch {
Entity entityOf(Platform platform) {
    return platform == Platform::Mac ? Entity::MacSoftware : platform == Platform::IPhone ? Entity::IPhoneSoftware : Entity::IPadSoftware;
}

bool searchUrl(const QUrl &base, const QString &term, const QString &country, Entity entity, int limit, QUrl *out, QString *error) {
    const QString trimmed = term.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > kMaxTermChars) return fail(error, "Enter a search term of at most 200 characters.");
    const QString name = entity == Entity::MacSoftware ? "macSoftware" : entity == Entity::IPhoneSoftware ? "software" : "iPadSoftware";
    return serviceUrl(base, "/search", {{"term", trimmed}, {"entity", name}, {"limit", QString::number(qBound(1, limit, kMaxLimit))}},
                      country, out, error);
}

bool lookupUrl(const QUrl &base, qint64 id, const QString &country, QUrl *out, QString *error, Entity entity) {
    if (id <= 0) return fail(error, "The app ID must be a positive number.");
    QList<QPair<QString, QString>> items{{"id", QString::number(id)}};
    if (entity == Entity::IPhoneSoftware) items << qMakePair(QString("entity"), QString("software"));
    return serviceUrl(base, "/lookup", items, country, out, error);
}

bool parse(const QByteArray &reply, QList<App> *out, QString *error, Entity asked) {
    if (reply.size() > kMaxReplyBytes) return fail(error, "The store reply is too large");
    const QJsonValue results = QJsonDocument::fromJson(reply).object().value("results");
    if (!results.isArray()) return fail(error, "Malformed store reply: not the expected JSON");
    QList<App> apps;
    for (const QJsonValue &value : results.toArray()) {
        const QJsonObject entry = value.toObject();
        const QString kind = entry.value("kind").toString();
        if (kind != "software" && kind != "mac-software") continue;
        const double id = entry.value("trackId").toDouble(-1);
        App app;
        app.bundleId = entry.value("bundleId").toString();
        if (!(id >= 1 && id < kMaxExactInteger && id == std::floor(id)) || !validBundleId(app.bundleId)) continue;
        app.id = qint64(id);
        const bool universal = kind == "software" && asked == Entity::MacSoftware;
        if (universal && !runsOnMac(entry.value("supportedDevices"))) continue; // no Mac version of it
        app.kind = kind == "software" && !universal ? Kind::Ios : Kind::Mac;
        app.platform = app.kind == Kind::Mac ? Platform::Mac : asked == Entity::IPhoneSoftware ? Platform::IPhone : Platform::IPad;
        app.name = entry.value("trackName").toString();
        app.version = entry.value("version").toString();
        app.currency = entry.value("currency").toString();
        const double price = entry.value("price").toDouble(-1); // -1 also when it is not a number
        if (price >= 0) app.price = price;
        bool number = false;
        const qint64 size = entry.value("fileSizeBytes").toString().toLongLong(&number);
        if (number && size > 0 && !universal) app.size = size; // of a universal app, that of the iPad version
        apps.append(app);
    }
    *out = apps;
    return true;
}

Client::Client(const Options &options, QObject *parent) : QObject(parent), options(options), network(new QNetworkAccessManager(this)) {
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, [this] {
        if (!reply) return;
        stopped = "The store did not answer in time";
        reply->abort();
    });
}

Client::~Client() { cancel(); }

bool Client::search(const QString &term, const QString &country, Entity entity, QString *error, int limit) {
    QUrl url;
    if (!searchUrl(options.baseUrl, term, country, entity, limit, &url, error)) return false;
    asked = entity;
    return start(url, error);
}

bool Client::lookup(qint64 id, const QString &country, QString *error, Entity entity) {
    QUrl url;
    if (!lookupUrl(options.baseUrl, id, country, &url, error, entity)) return false;
    asked = entity;
    return start(url, error);
}

void Client::cancel() {
    timer.stop();
    if (!reply) return;
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
    reply = nullptr;
}

bool Client::start(const QUrl &url, QString *error) {
    cancel();
    if (url.scheme() != "https" && !(url.scheme() == "http" && url.host() == "127.0.0.1"))
        return fail(error, "Only HTTPS store requests are allowed.");
    QNetworkRequest request(url);
    // Every redirect is refused, so the request cannot be sent on to another host.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    body.clear();
    stopped.clear();
    reply = network->get(request);
    reply->setReadBufferSize(1 << 20);
    connect(reply.data(), &QNetworkReply::readyRead, this, &Client::receive);
    connect(reply.data(), &QNetworkReply::finished, this, &Client::complete);
    timer.start(options.timeoutMs);
    return true;
}

void Client::receive() {
    if (!reply || !stopped.isEmpty() || !reply->isOpen()) return;
    body += reply->readAll();
    if (body.size() <= kMaxReplyBytes) return;
    stopped = "The store reply is too large";
    reply->abort();
}

void Client::complete() {
    receive();
    timer.stop();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    QString error = stopped;
    if (error.isEmpty()) {
        if (status >= 300 && status < 400) error = "The store sent a redirect, which is refused";
        else if (status && status != 200) error = QString("The store answered HTTP %1").arg(status);
        else if (reply->error() != QNetworkReply::NoError) error = "Cannot reach the store: " + reply->errorString();
    }
    reply->deleteLater();
    reply = nullptr;
    QList<App> apps;
    if (error.isEmpty()) parse(body, &apps, &error, asked);
    body.clear();
    emit finished(apps, error); // last: a receiver may start the next request
}
}
