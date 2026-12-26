// SPDX-License-Identifier: GPL-3.0-or-later
// Every reply here is synthetic and served from 127.0.0.1 by this file.
#include "storesearch.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <memory>

using namespace StoreSearch;

static QByteArray reply(const QList<QJsonObject> &entries) {
    QJsonArray results;
    for (const QJsonObject &entry : entries) results.append(entry);
    return QJsonDocument(QJsonObject{{"resultCount", results.size()}, {"results", results}}).toJson();
}
static QJsonObject entry(const QString &kind = "software") {
    return {{"kind", kind}, {"trackId", 1234567890}, {"bundleId", "org.example.notes"}, {"trackName", "Example Notes"},
            {"version", "1.2"}, {"price", 0}, {"currency", "USD"}, {"fileSizeBytes", "5000000000"}};
}

// Answers every request with `response`; an empty one leaves the request open.
struct Server {
    QTcpServer tcp;
    QByteArray response, request;
    int missing = 0; // bytes declared but never sent: the connection then stays open
    Server() {
        tcp.listen(QHostAddress::LocalHost);
        QObject::connect(&tcp, &QTcpServer::newConnection, &tcp, [this] {
            QTcpSocket *socket = tcp.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                request += socket->readAll();
                if (!request.contains("\r\n\r\n") || response.isEmpty()) return;
                socket->write(response);
                if (!missing) socket->disconnectFromHost();
            });
        });
    }
    void answer(const QByteArray &body, const QByteArray &status = "200 OK", const QByteArray &headers = {}) {
        response = "HTTP/1.1 " + status + "\r\n" + headers + "Content-Length: " + QByteArray::number(body.size() + missing)
                   + "\r\nConnection: close\r\n\r\n" + body;
    }
    Client::Options options() const {
        return {QUrl(QString("http://127.0.0.1:%1").arg(tcp.serverPort())), 10000};
    }
};

struct Got {
    int count = 0; QList<App> apps; QString error;
    explicit Got(Client &client) {
        QObject::connect(&client, &Client::finished, &client, [this](const QList<App> &a, const QString &e) { ++count; apps = a; error = e; });
    }
};

class StoreSearchTest : public QObject {
    Q_OBJECT
private slots:
    void onlyTheMacDeviceMakesAMacVersion_data() {
        QTest::addColumn<QByteArray>("devices"); QTest::addColumn<bool>("mac");
        const QByteArray device = "\"MacDesktop-MacDesktop\"";
        QTest::newRow("among others") << "[\"iPadAir-iPadAir\"," + device + "]" << true;
        QTest::newRow("missing") << QByteArray() << false;
        QTest::newRow("empty") << QByteArray("[]") << false;
        QTest::newRow("not an array") << device << false;
        QTest::newRow("a key") << "{" + device + ":1}" << false;
        QTest::newRow("another device") << QByteArray("[\"iPadAir-iPadAir\"]") << false;
        QTest::newRow("part of a name") << QByteArray("[\"MacDesktop-MacDesktop2\",\"MacDesktop\",\"macdesktop-macdesktop\"]") << false;
        QTest::newRow("a number too") << "[1," + device + "]" << false;
        QTest::newRow("null after it") << "[" + device + ",null]" << false;
        QTest::newRow("nested") << "[[" + device + "]]" << false;
    }
    void onlyTheMacDeviceMakesAMacVersion() {
        QFETCH(QByteArray, devices); QFETCH(bool, mac);
        const QByteArray reply = R"({"results":[{"kind":"software","trackId":1,"bundleId":"a.b","price":2,"fileSizeBytes":"100")"
                                 + (devices.isEmpty() ? QByteArray() : ",\"supportedDevices\":" + devices) + "}]}";
        QList<App> apps;
        QString error;
        QVERIFY(parse(reply, &apps, &error, Entity::MacSoftware));
        QCOMPARE(apps.size(), mac ? 1 : 0);
        if (mac) {
            QVERIFY(apps[0].kind == Kind::Mac && apps[0].platform == Platform::Mac);
            QVERIFY(!apps[0].size); // the reply's is that of the iPad version
            QCOMPARE(apps[0].price.value_or(0), 2.0);
        }
        for (const Entity asked : {Entity::IPadSoftware, Entity::IPhoneSoftware}) { // whatever the devices say
            QVERIFY(parse(reply, &apps, &error, asked));
            QCOMPARE(apps.size(), 1);
            QVERIFY(apps[0].kind == Kind::Ios && apps[0].platform != Platform::Mac);
            QCOMPARE(apps[0].size.value_or(0), 100);
        }
    }
    void urls() {
        const QUrl base = Client::Options().baseUrl;
        QUrl url; QString error; // the first one: trimmed, encoded, limit capped
        QVERIFY(searchUrl(base, QString::fromUtf8(" a b&c+d=é "), "DE", Entity::IPadSoftware, 1000, &url, &error));
        QCOMPARE(url.toEncoded(), QByteArray("https://itunes.apple.com/search?term=a%20b%26c%2Bd%3D%C3%A9&entity=iPadSoftware&limit=200&country=de"));
        QVERIFY(searchUrl(base, "x", "us", Entity::MacSoftware, 0, &url, &error));
        QCOMPARE(url.query(), QString("term=x&entity=macSoftware&limit=1&country=us"));
        QVERIFY(searchUrl(base, "x", "us", Entity::IPhoneSoftware, 1, &url, &error));
        QCOMPARE(url.query(), QString("term=x&entity=software&limit=1&country=us"));
        QVERIFY(lookupUrl(base, 7, "us", &url, &error, Entity::IPhoneSoftware));
        QCOMPARE(url.query(), QString("id=7&entity=software&country=us"));
        // The service calls iPhone and iPad apps alike "software": the platform is what was asked for, but a Mac app stays one.
        QList<App> both;
        const QByteArray reply = R"({"results":[{"kind":"software","trackId":1,"bundleId":"a.b"},)"
                                 R"({"kind":"mac-software","trackId":2,"bundleId":"c.d"}]})";
        for (const Entity asked : {Entity::IPadSoftware, Entity::IPhoneSoftware, Entity::MacSoftware}) {
            QVERIFY(parse(reply, &both, &error, asked));
            QCOMPARE(both.size(), asked == Entity::MacSoftware ? 1 : 2); // no device says that the first has a Mac version
            if (asked != Entity::MacSoftware) QVERIFY(both[0].platform == (asked == Entity::IPhoneSoftware ? Platform::IPhone : Platform::IPad));
            QVERIFY(both.last().platform == Platform::Mac);
        }
        QVERIFY(lookupUrl(base, qint64(1234567890), "us", &url, &error));
        QCOMPARE(url.toString(), QString("https://itunes.apple.com/lookup?id=1234567890&country=us"));
    }
    void badInputIsRefused() {
        const QUrl base = Client::Options().baseUrl;
        QUrl url; QString error;
        for (const char *country : {"", "u", "usa", "u1", "u&", "us\n"}) QVERIFY2(!searchUrl(base, "x", country, Entity::IPadSoftware, 1, &url, &error), country);
        for (const QString &term : {QString("  "), QString(201, 'a')}) QVERIFY(!searchUrl(base, term, "us", Entity::IPadSoftware, 1, &url, &error));
        QVERIFY(!lookupUrl(base, qint64(0), "us", &url, &error));
        QVERIFY(!error.isEmpty() && url.isEmpty());
        Client::Options options; options.baseUrl = QUrl("http://example.invalid");
        Client client(options); Got got(client); error.clear();
        QVERIFY(!client.search("x", "us", Entity::IPadSoftware, &error));
        QVERIFY(error.contains("HTTPS")); QCOMPARE(got.count, 0);
    }
    void parsesFields() {
        QList<App> apps; QString error; QJsonObject mac = entry("mac-software"); mac["price"] = 4.99;
        QVERIFY2(parse(reply({entry(), mac}), &apps, &error), qPrintable(error));
        QCOMPARE(apps.size(), 2);
        const App &a = apps[0];
        QCOMPARE(a.id, 1234567890); QCOMPARE(a.bundleId, "org.example.notes"); QCOMPARE(a.name, "Example Notes");
        QCOMPARE(a.version, "1.2"); QCOMPARE(a.currency, "USD"); QCOMPARE(a.size.value_or(0), 5000000000LL);
        QVERIFY(a.kind == Kind::Ios); QVERIFY(a.isFree());
        QVERIFY(apps[1].kind == Kind::Mac); QVERIFY(apps[1].platform == Platform::Mac && a.platform == Platform::IPad); QVERIFY(!apps[1].isFree()); QCOMPARE(apps[1].price.value_or(0), 4.99);
    }
    void unknownPriceAndSize() {
        QList<QJsonObject> entries;
        for (const QJsonValue &price : {QJsonValue(QJsonValue::Undefined), QJsonValue(), QJsonValue("0"), QJsonValue(-1)}) {
            QJsonObject e = entry(); e["price"] = price; e["fileSizeBytes"] = "12x"; entries << e;
        }
        QList<App> apps; QString error;
        QVERIFY(parse(reply(entries), &apps, &error)); QCOMPARE(apps.size(), 4);
        for (const App &a : apps) { QVERIFY(!a.price); QVERIFY(!a.isFree()); QVERIFY(!a.size); }
    }
    void skipsUnusableEntries() {
        QList<QJsonObject> entries{entry("song"), entry("")};
        for (const QJsonValue &id : {QJsonValue(), QJsonValue("5"), QJsonValue(0), QJsonValue(1.5), QJsonValue(1e300)}) {
            QJsonObject e = entry(); e["trackId"] = id; entries << e;
        }
        for (const char *id : {"", "-x", "a b", "a&id=1"}) { QJsonObject bad = entry(); bad["bundleId"] = id; entries << bad; }
        QList<App> apps; QString error;
        QVERIFY(parse(reply(entries), &apps, &error) && apps.isEmpty());
    }
    void unexpectedRepliesAreErrors() {
        for (const QByteArray &bad : {QByteArray(), QByteArray("<html>"), QByteArray("[]"), QByteArray("{}"),
                                      QByteArray("{\"results\":{}}"), reply({}) + QByteArray(kMaxReplyBytes, ' ')}) {
            QList<App> apps; QString error;
            QVERIFY(!parse(bad, &apps, &error)); QVERIFY(!error.isEmpty());
        }
    }
    void fetches() {
        Server server; server.answer(reply({entry()}));
        Client client(server.options()); Got got(client); QString error;
        QVERIFY(client.search("notes", "us", Entity::IPadSoftware, &error));
        QCOMPARE(got.count, 0); // asynchronous
        QTRY_COMPARE(got.count, 1);
        QVERIFY2(got.error.isEmpty() && got.apps.size() == 1, qPrintable(got.error));
        QVERIFY(server.request.startsWith("GET /search?term=notes&entity=iPadSoftware&limit=50&country=us "));
    }
    void serverFailures_data() {
        QTest::addColumn<QByteArray>("body"); QTest::addColumn<QByteArray>("status");
        QTest::addColumn<QString>("expected");
        QTest::newRow("redirect") << QByteArray() << QByteArray("302 Found") << "redirect";
        QTest::newRow("http error") << QByteArray() << QByteArray("503 Unavailable") << "HTTP 503";
        QTest::newRow("too large") << QByteArray(kMaxReplyBytes + 1, ' ') << QByteArray("200 OK") << "too large";
        QTest::newRow("not json") << QByteArray("<html>") << QByteArray("200 OK") << "Malformed";
        QTest::newRow("no answer") << QByteArray() << QByteArray() << "in time";
    }
    void serverFailures() {
        QFETCH(QByteArray, body); QFETCH(QByteArray, status); QFETCH(QString, expected);
        Server server; server.missing = expected == "too large"; // only the cap ends that one before the time limit
        if (!status.isEmpty()) server.answer(body, status, "Location: https://example.invalid/\r\n");
        Client::Options options = server.options(); options.timeoutMs = status.isEmpty() ? 200 : 5000;
        Client client(options); Got got(client); QString error;
        QVERIFY(client.lookup(qint64(1), "us", &error));
        QTRY_COMPARE_WITH_TIMEOUT(got.count, 1, 20000);
        QVERIFY2(got.error.contains(expected) && got.apps.isEmpty(), qPrintable(got.error));
    }
    void destroyedDuringARequest() {
        Server server; auto client = std::make_unique<Client>(server.options()); Got got(*client); QString error;
        QVERIFY(client->lookup(qint64(1), "us", &error));
        QTRY_VERIFY(!server.request.isEmpty()); client.reset(); QTest::qWait(50);
        QCOMPARE(got.count, 0);
    }
    void cancelIsSilent() {
        Server server; // no answer yet
        Client client(server.options()); Got got(client); QString error;
        QVERIFY(client.lookup(qint64(1), "us", &error));
        QTRY_VERIFY(!server.request.isEmpty()); client.cancel(); QTest::qWait(200);
        QCOMPARE(got.count, 0);
        server.answer(reply({entry()})); server.request.clear();
        QVERIFY(client.lookup(qint64(1), "us", &error));
        QTRY_COMPARE(got.count, 1); QCOMPARE(got.apps.size(), 1);
    }
};
QTEST_GUILESS_MAIN(StoreSearchTest)
#include "storesearch_test.moc"
