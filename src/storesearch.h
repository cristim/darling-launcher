// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QList>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;

// Search and lookup in Apple's public iTunes Search service, which needs no sign-in. Replies are untrusted.
namespace StoreSearch {
constexpr qsizetype kMaxReplyBytes = 8 << 20;

enum class Entity { IPadSoftware, MacSoftware, IPhoneSoftware }; // what is asked for
enum class Kind { Ios, Mac };                             // what a result is
// Which of Apple's platforms an app is offered and listed for. The account keeps one list of apps for each.
enum class Platform { IPad, Mac, IPhone };
// What is asked of the service for an app of this platform.
Entity entityOf(Platform platform);

struct App {
    qint64 id = 0;
    QString bundleId, name, version;
    std::optional<double> price; // absent means unknown, which is not free
    QString currency;
    std::optional<qint64> size; // bytes
    Kind kind = Kind::Ios;
    Platform platform = Platform::IPad; // Mac if and only if kind is; else what was asked for, as the service does not say
    bool isFree() const { return price && *price == 0; }
};

// country is two ASCII letters. Each fails with the reason and leaves *out alone.
bool searchUrl(const QUrl &base, const QString &term, const QString &country, Entity entity, int limit, QUrl *out, QString *error);
bool lookupUrl(const QUrl &base, qint64 id, const QString &country, QUrl *out, QString *error,
               Entity entity = Entity::IPadSoftware);
// Results of another kind, or without a valid id or bundle ID, are left out. When a Mac app is asked for, a result of kind
// "software" is one if its devices say so (its size is then unknown), and is left out otherwise.
bool parse(const QByteArray &reply, QList<App> *out, QString *error, Entity asked = Entity::IPadSoftware);

// One request at a time: a new one cancels the one before. A request that returns true ends in one finished()
// signal unless it is cancelled; one that returns false emits nothing.
class Client : public QObject {
    Q_OBJECT
public:
    struct Options {
        QUrl baseUrl = QUrl("https://itunes.apple.com"); // for tests; plain http is accepted for 127.0.0.1 only
        int timeoutMs = 30000;                           // for the whole request
    };
    explicit Client(const Options &options, QObject *parent = nullptr);
    ~Client() override;
    bool search(const QString &term, const QString &country, Entity entity, QString *error, int limit = 50);
    bool lookup(qint64 id, const QString &country, QString *error, Entity entity = Entity::IPadSoftware);
    void cancel();
signals:
    void finished(const QList<StoreSearch::App> &apps, const QString &error); // apps is empty when error is not
private:
    bool start(const QUrl &url, QString *error);
    void receive();
    void complete();
    Options options;
    QNetworkAccessManager *network;
    QPointer<QNetworkReply> reply;
    QTimer timer;
    Entity asked = Entity::IPadSoftware; // by the request that is running
    QByteArray body;
    QString stopped; // why this class aborted the reply
};
}
