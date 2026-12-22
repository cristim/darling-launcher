// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightliescli.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

// Every write fails, as to a full disk or a closed descriptor.
class FailingDevice : public QIODevice {
protected:
    qint64 readData(char *, qint64) override { return -1; }
    qint64 writeData(const char *, qint64) override { return -1; }
};

// Answers each request with the next queued response; an empty one is never answered.
class FakeBucket : public QTcpServer {
public:
    QList<QByteArray> responses, requests;
    FakeBucket() {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *socket = nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                requests << socket->readAll().split('\r').first();
                const QByteArray response = responses.isEmpty() ? QByteArray() : responses.takeFirst();
                if (response.isEmpty()) return;
                socket->write(response);
                socket->disconnectFromHost();
            });
        });
    }
    QUrl url() const { return QUrl(QString("http://127.0.0.1:%1/o").arg(serverPort())); }
};

static QByteArray http(const QByteArray &body, const QByteArray &status = "200 OK") {
    return "HTTP/1.1 " + status + "\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}
static QJsonObject object(const QString &date, const QString &sha, const QString &kind, double size = 100) {
    return {{"name", QString("nightly/%1/darling-%1-%2-%3").arg(date, sha, kind)}, {"size", size},
            {"timeModified", "2026-12-21T03:56:57.466Z"}, {"md5", "YTll8GvK7TnhbXMF7DQigg=="}};
}
static QByteArray page(const QJsonArray &objects, const QString &next = {}) {
    QJsonObject root{{"objects", objects}};
    if (!next.isEmpty()) root["nextStartWith"] = next;
    return http(QJsonDocument(root).toJson());
}
static const QString kOld = "1111111111", kNew = "a187a99405";

class NightliesTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
private slots:
    void initTestCase() { qputenv("HOME", home.path().toUtf8()); }

    void listsAcrossPagesNewestFirstAndMarksIncomplete() {
        FakeBucket bucket;
        bucket.responses = {
            page({object("20261220", kOld, "macho.tar.xz"), object("20261220", kOld, "SHA256SUMS")}, "nightly/20261221/x"),
            page({object("20261221", kNew, "SHA256SUMS"), object("20261221", kNew, "host-x86_64.tar.xz"), object("20261221", kNew, "macho.tar.xz"),
                  QJsonObject{{"name", "nightly/README.md"}}, object("20261221", "../../etc0", "macho.tar.xz")})};
        QList<Nightly> builds;
        QString error;
        QVERIFY2(Nightlies::list("x86_64", &builds, &error, bucket.url()), qPrintable(error));
        QCOMPARE(builds.size(), 2);
        QCOMPARE(builds[0].id, "nightly-20261221-" + kNew);
        QVERIFY(builds[0].complete());
        QCOMPARE(builds[0].host.url.path(), "/o/nightly/20261221/darling-20261221-" + kNew + "-host-x86_64.tar.xz");
        QVERIFY(!builds[1].complete());
        QCOMPARE(bucket.requests.size(), 2);
        QVERIFY2(bucket.requests[1].contains("&start=nightly%2F20261221%2Fx "), bucket.requests[1].constData());
    }

    void otherArchitectureArchiveDoesNotCount() {
        FakeBucket bucket;
        bucket.responses = {page({object("20261221", kNew, "macho.tar.xz"), object("20261221", kNew, "SHA256SUMS"),
                                  object("20261221", kNew, "host-x86_64.tar.xz")})};
        QList<Nightly> builds;
        QString error;
        QVERIFY2(Nightlies::list("arm64", &builds, &error, bucket.url()), qPrintable(error));
        QVERIFY(!builds.value(0).complete());
    }

    void badFilesMakeOnlyTheirBuildIncomplete() {
        QJsonObject badMd5 = object("20261221", kNew, "macho.tar.xz"), badTime = object("20261220", kOld, "macho.tar.xz");
        badMd5["md5"] = "nope";
        badTime["timeModified"] = "yesterday";
        QJsonObject misfiled = object("20261219", kOld, "macho.tar.xz");
        misfiled["name"] = "nightly/20261218/darling-20261219-" + kOld + "-macho.tar.xz";
        const QString other = "2222222222";
        FakeBucket bucket;
        bucket.responses = {page({badMd5, object("20261221", kNew, "host-x86_64.tar.xz"), object("20261221", kNew, "SHA256SUMS", 0),
                                  object("20261221", other, "macho.tar.xz"), object("20261221", other, "host-x86_64.tar.xz"),
                                  object("20261221", other, "SHA256SUMS"), badTime, object("20261220", kOld, "host-x86_64.tar.xz", 5e9), misfiled,
                                  object("20261222", kNew, "macho.tar.xz.sig")})};
        QList<Nightly> builds;
        QString error;
        QVERIFY2(Nightlies::list("x86_64", &builds, &error, bucket.url()), qPrintable(error));
        QCOMPARE(builds.size(), 3);
        QMap<QString, Nightly> byId;
        for (const Nightly &build : builds) byId[build.id] = build;
        QVERIFY(byId["nightly-20261221-" + other].complete());
        const Nightly bad = byId["nightly-20261221-" + kNew];
        QVERIFY(!bad.complete() && bad.macho.name.isEmpty() && bad.sums.name.isEmpty());
        QCOMPARE(bad.problems.value("macho"), "bad md5");
        QCOMPARE(bad.problems.value("sha256sums"), "bad size");
        QCOMPARE(byId["nightly-20261220-" + kOld].problems.value("macho"), "bad timeModified");
        QCOMPARE(byId["nightly-20261220-" + kOld].problems.value("host"), "over the size limit");
    }

    void failures_data() {
        QTest::addColumn<QByteArray>("response");
        QTest::addColumn<QString>("expected");
        QTest::newRow("redirect") << QByteArray("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/\r\nContent-Length: 0\r\n\r\n") << "redirect";
        QTest::newRow("status") << http("no", "500 Error") << "HTTP 500";
        QTest::newRow("json") << http("{") << "Malformed";
        QTest::newRow("large") << http(QByteArray((1 << 20) + 1, ' ')) << "too large";
        QTest::newRow("duplicate") << page({object("20261221", kNew, "macho.tar.xz"), object("20261221", kNew, "macho.tar.xz")}) << "duplicate";
        QTest::newRow("truncated") << page({}).chopped(5) << "Cannot reach";
        QTest::newRow("loop") << page({}, "a") << "nextStartWith";
        QTest::newRow("huge next") << page({}, QString(1025, 'a')) << "nextStartWith";
        QTest::newRow("timeout") << QByteArray() << "Timed out";
    }
    void failures() {
        QFETCH(QByteArray, response);
        QFETCH(QString, expected);
        FakeBucket bucket;
        bucket.responses = {response, response};
        QList<Nightly> builds;
        QString error;
        QVERIFY(!Nightlies::list("x86_64", &builds, &error, bucket.url(), 2000));
        QVERIFY2(error.contains(expected), qPrintable(error));
        QVERIFY(builds.isEmpty());
    }

    void sizeLimitIsInclusive() {
        FakeBucket bucket;
        bucket.responses = {page({object("20261221", kNew, "macho.tar.xz", double(Nightlies::kMaxArchiveBytes)),
                                  object("20261221", kNew, "host-x86_64.tar.xz", double(Nightlies::kMaxArchiveBytes) + 1)})};
        QList<Nightly> builds;
        QString error;
        QVERIFY2(Nightlies::list("x86_64", &builds, &error, bucket.url()), qPrintable(error));
        QCOMPARE(builds.value(0).macho.size, Nightlies::kMaxArchiveBytes);
        QCOMPARE(builds.value(0).problems.value("host"), "over the size limit");
    }

    void stopsAtThePageCap() {
        FakeBucket bucket;
        for (int i = 0; i < 25; ++i) bucket.responses << page({}, QString("a%1").arg(i, 2, 10, QChar('0')));
        QList<Nightly> builds;
        QString error;
        QVERIFY(!Nightlies::list("x86_64", &builds, &error, bucket.url()));
        QVERIFY2(error.contains("too many pages"), qPrintable(error));
        QCOMPARE(bucket.requests.size(), 20);
    }

    void namesWithEscapesAreCountedAndNeverPrinted() {
        if (QSysInfo::currentCpuArchitecture() != "x86_64" && QSysInfo::currentCpuArchitecture() != "arm64") QSKIP("no nightly architecture");
        const QString good = object("20261221", kNew, "macho.tar.xz")["name"].toString();
        FakeBucket bucket;
        bucket.responses = {page({object("20261221", kNew, "macho.tar.xz"), QJsonObject{{"name", good + "\n"}},
                                  QJsonObject{{"name", good + QChar(0x1b) + "[2J"}}, QJsonObject{{"name", "nightly/\t../x"}}})};
        QString outText, errText;
        QTextStream out(&outText), err(&errText);
        QCOMPARE(nightliesMainAt(bucket.url(), {"list"}, out, err), 0);
        QVERIFY2(errText.contains("3 unrecognised"), qPrintable(errText));
        QVERIFY(errText.contains("not signed"));
        QCOMPARE(outText.count('\n'), 1);
        QVERIFY(!(outText + errText).contains(QChar(0x1b)));
    }

    void helpAndUnknownVerbs() {
        for (const QStringList &args : QList<QStringList>{{"-h"}, {"--help"}, {"list", "-h"}}) {
            QString outText, errText;
            QTextStream out(&outText), err(&errText);
            QCOMPARE(nightliesMain(args, out, err), 0);
            QVERIFY(outText.contains("not signed") && errText.isEmpty());
        }
        for (const QStringList &args : QList<QStringList>{{"--json"}, {"bogus", "--json"}}) {
            QString outText, errText;
            QTextStream out(&outText), err(&errText);
            QCOMPARE(nightliesMain(args, out, err), 2);
            const QJsonObject result = QJsonDocument::fromJson(outText.toUtf8()).object();
            QCOMPARE(result["exitCode"].toInt(), 2);
            QCOMPARE(result["error"].toObject()["code"].toString(), "invalid-input");
        }
    }

    void failedWritesExitFour() {
        if (QSysInfo::currentCpuArchitecture() != "x86_64" && QSysInfo::currentCpuArchitecture() != "arm64") QSKIP("no nightly architecture");
        for (const QStringList &args : QList<QStringList>{{"--help"}, {"list"}, {"list", "--json"}}) {
            FakeBucket bucket;
            bucket.responses = {page({object("20261221", kNew, "macho.tar.xz")})};
            FailingDevice device;
            QVERIFY(device.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
            QString errText;
            QTextStream out(&device), err(&errText);
            QCOMPARE(nightliesMainAt(bucket.url(), args, out, err), 4);
        }
    }

    void redirectIsNotFollowed() {
        FakeBucket bucket; // a followed redirect would reach the valid page
        bucket.responses = {"HTTP/1.1 302 Found\r\nLocation: /o2\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", page({})};
        QList<Nightly> builds;
        QString error;
        QVERIFY(!Nightlies::list("x86_64", &builds, &error, bucket.url(), 2000));
        QVERIFY2(error.contains("redirect"), qPrintable(error));
        QCOMPARE(bucket.requests.size(), 1);
    }

    void unreachableServer() {
        QList<Nightly> builds;
        QString error;
        QVERIFY(!Nightlies::list("x86_64", &builds, &error, QUrl("http://127.0.0.1:1/o"), 2000));
        QVERIFY2(error.startsWith("Cannot reach"), qPrintable(error));
    }

    void cliLimitJsonAndUsage() {
        if (QSysInfo::currentCpuArchitecture() != "x86_64" && QSysInfo::currentCpuArchitecture() != "arm64") QSKIP("no nightly architecture");
        FakeBucket bucket;
        bucket.responses = {page({object("20261220", kOld, "macho.tar.xz"), object("20261221", kNew, "macho.tar.xz")})};
        QString outText, errText;
        QTextStream out(&outText), err(&errText);
        QCOMPARE(nightliesMainAt(bucket.url(), {"list", "--json", "--limit", "1"}, out, err), 0);
        const QJsonArray array = QJsonDocument::fromJson(outText.toUtf8()).object()["data"].toObject()["builds"].toArray();
        QCOMPARE(array.size(), 1);
        QCOMPARE(array[0].toObject()["id"].toString(), "nightly-20261221-" + kNew);
        QCOMPARE(array[0].toObject()["complete"].toBool(), false);
        for (const QStringList &args : QList<QStringList>{{}, {"install"}, {"list", "--limit"}, {"list", "--limit", "0"}, {"list", "--url", "x"}})
            QCOMPARE(nightliesMainAt(bucket.url(), args, out, err), 2);
    }

    void cliJsonKeepsReasonsApartAndCountsUnknownNames() {
        if (QSysInfo::currentCpuArchitecture() != "x86_64" && QSysInfo::currentCpuArchitecture() != "arm64") QSKIP("no nightly architecture");
        FakeBucket bucket;
        bucket.responses = {page({object("20261221", kNew, "macho.tar.xz", 0), QJsonObject{{"name", "nightly/README.md"}},
                                  QJsonObject{{"name", "nightly/20261222/darling-renamed.tar.zst"}}})};
        QString outText, errText;
        QTextStream out(&outText), err(&errText);
        QCOMPARE(nightliesMainAt(bucket.url(), {"list", "--json"}, out, err), 0);
        const QJsonObject envelope = QJsonDocument::fromJson(outText.toUtf8()).object();
        QVERIFY(envelope["ok"].toBool());
        QCOMPARE(envelope["data"].toObject()["signed"], QJsonValue(false));
        const QJsonObject root = envelope["data"].toObject();
        const QJsonObject build = root["builds"].toArray()[0].toObject();
        QCOMPARE(root["unrecognised"].toInt(), 1);
        QCOMPARE(build["missing"].toArray(), QJsonArray({"macho", "host", "sha256sums"}));
        QCOMPARE(build["problems"].toObject(), (QJsonObject{{"macho", "bad size"}}));
        QVERIFY(build["modified"].isNull());
        QVERIFY2(errText.startsWith("note: 1 unrecognised"), qPrintable(errText));
    }

    void cliFailsWhenNoNameIsRecognised() {
        if (QSysInfo::currentCpuArchitecture() != "x86_64" && QSysInfo::currentCpuArchitecture() != "arm64") QSKIP("no nightly architecture");
        FakeBucket bucket;
        bucket.responses = {page({QJsonObject{{"name", "nightly/README.md"}}, QJsonObject{{"name", "nightly/20261222/darling-renamed.tar.zst"}}})};
        QString outText, errText;
        QTextStream out(&outText), err(&errText);
        QCOMPARE(nightliesMainAt(bucket.url(), {"list"}, out, err), 3);
        QVERIFY2(errText.startsWith("No nightly build recognised"), qPrintable(errText));
        QVERIFY(outText.isEmpty());
        QCOMPARE(nightliesMainAt(QUrl("http://127.0.0.1:1/o"), {"list", "--json"}, out, err), 3);
        const QJsonObject failure = QJsonDocument::fromJson(outText.toUtf8()).object();
        QCOMPARE(failure["ok"].toBool(true), false);
        QCOMPARE(failure["exitCode"].toInt(), 3);
        QCOMPARE(failure["error"].toObject()["code"].toString(), "source-unavailable");
    }
};
QTEST_GUILESS_MAIN(NightliesTest)
#include "nightlies_test.moc"
