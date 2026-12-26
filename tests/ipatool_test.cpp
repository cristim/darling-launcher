// SPDX-License-Identifier: GPL-3.0-or-later
// Argument lists and parsing only: no process, no network.
#include "ipatool.h"
#include <QTemporaryDir>
#include <QtTest>

using namespace IpaTool;

static StoreSearch::App app(std::optional<double> price = 0.0) {
    StoreSearch::App a;
    a.id = 42; a.bundleId = "org.example.notes"; a.price = price;
    return a;
}

class IpaToolTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    const QStringList tail{"--non-interactive", "--format", "json"};

private slots:
    void arguments() {
        Command c; QString error;
        QCOMPARE(Command::authInfo().arguments(), QStringList({"auth", "info"}) + tail);
        QVERIFY(Command::listPurchases(Platform::IPad, 3, &c, &error));
        QCOMPARE(c.arguments(), QStringList({"list-purchases", "--platform", "ipad", "--page", "3", "--max-results", "100"}) + tail);
        QVERIFY(!Command::listPurchases(Platform::IPad, 0, &c, &error));
        QVERIFY(Command::purchase(app(), false, &c, &error));
        QCOMPARE(c.arguments(), QStringList({"purchase", "-b", "org.example.notes", "--platform", "ipad"}) + tail);
        // Owned: downloaded whatever the price is, by ID and bundle ID.
        for (const std::optional<double> price : {std::optional<double>(), std::optional<double>(9.99), std::optional<double>(0)}) {
            QVERIFY(Command::download(app(price), true, dir.path(), &c, &error));
            QCOMPARE(c.arguments(), QStringList({"download", "-i", "42", "-b", "org.example.notes", "--platform", "ipad", "-o", dir.path()}) + tail);
        }
    }
    void refusals() {
        Command c; QString error;
        QVERIFY(!Command::purchase(app(), true, &c, &error));
        QVERIFY(error.contains("already owns"));
        for (const std::optional<double> price : {std::optional<double>(), std::optional<double>(0.99)}) {
            QVERIFY(!Command::purchase(app(price), false, &c, &error));
            QVERIFY(!Command::download(app(price), false, dir.path(), &c, &error));
        }
        StoreSearch::App mac = app();
        mac.kind = StoreSearch::Kind::Mac;
        mac.platform = Platform::Mac;
        StoreSearch::App onlyKind = app(), onlyPlatform = app();
        onlyKind.kind = StoreSearch::Kind::Mac;
        onlyPlatform.platform = Platform::Mac;
        for (const StoreSearch::App &which : {onlyKind, onlyPlatform}) { // neither is taken for the other platform
            QVERIFY(!Command::purchase(which, false, &c, &error));
            QVERIFY(error.contains("not of the platform"));
            error.clear();
            QVERIFY(!Command::download(which, true, dir.path(), &c, &error));
            QVERIFY(error.contains("not of the platform"));
        }
        QVERIFY(Command::purchase(mac, false, &c, &error));
        QVERIFY(c.arguments().join(' ').contains("--platform macos"));
        QVERIFY(Command::download(mac, true, dir.path(), &c, &error));
        QVERIFY(c.arguments().join(' ').contains("--platform macos"));
        c = {};
        StoreSearch::App flag = app();
        flag.bundleId = "--purchase";
        QVERIFY(!Command::download(flag, true, dir.path(), &c, &error));
        QVERIFY(!Command::download(app(), true, "relative", &c, &error));
        QCOMPARE(c.type(), Command::Type::None);
    }
    void states_data() {
        QTest::addColumn<QByteArray>("error");
        QTest::addColumn<int>("state");
        QTest::newRow("passphrase") << QByteArray("failed to get account: keychain passphrase is required when not running") << int(State::NoKeyring);
        QTest::newRow("none") << QByteArray("failed to get account: The specified item could not be found in the keyring") << int(State::NotSignedIn);
        QTest::newRow("code") << QByteArray("auth code is required") << int(State::SignInAgain);
        QTest::newRow("credentials") << QByteArray("invalid credentials") << int(State::SignInAgain);
        QTest::newRow("token") << QByteArray("password token is expired") << int(State::SignInAgain);
        QTest::newRow("apple") << QByteArray("Your Apple Account session has ended. Please log in once more.") << int(State::Error);
        QTest::newRow("other") << QByteArray("license is required") << int(State::Error);
    }
    void states() {
        QFETCH(QByteArray, error);
        QFETCH(int, state);
        const Reply r = parse(Command::authInfo(), "noise\n{\"level\":\"error\",\"error\":\"" + error + "\",\"success\":false}\n", 1);
        QCOMPARE(int(r.state), state);
        QCOMPARE(r.message, QString(error));
    }
    void results() {
        const Reply info = parse(Command::authInfo(), "junk\n[1]\n{\"level\":\"info\",\"name\":\"N\",\"email\":\"a@example.invalid\",\"success\":true}\n", 0);
        QCOMPARE(info.state, State::Ready);
        QCOMPARE(info.email, QString("a@example.invalid"));
        Command list, buy, get; QString error;
        QVERIFY(Command::listPurchases(Platform::IPad, 1, &list, &error));
        const Reply owned = parse(list, R"({"count":2,"totalCount":101,"apps":[{"id":7,"bundleID":"a.b","name":"A","price":0,"platforms":["ipad"]},{"id":0}]})", 0);
        QCOMPARE(owned.state, State::Ready);
        QCOMPARE(owned.apps.size(), 1);
        QCOMPARE(owned.apps[0].id, qint64(7));
        QCOMPARE(owned.totalCount, 101);
        QVERIFY(Command::purchase(app(), false, &buy, &error));
        QCOMPARE(parse(buy, R"({"alreadyOwned":true,"success":true})", 0).state, State::Ready);
        QVERIFY(Command::download(app(), false, dir.path(), &get, &error));
        const QByteArray file = dir.path().toUtf8() + "/a.ipa";
        QCOMPARE(parse(get, "{\"output\":\"" + file + "\",\"success\":true}", 0).output, QString(file));
        for (const QByteArray &outside : {QByteArray("/etc/passwd"), dir.path().toUtf8() + "/../a.ipa"})
            QCOMPARE(parse(get, "{\"output\":\"" + outside + "\",\"success\":true}", 0).state, State::Error);
    }
    void untrustedOutput() {
        const Command c = Command::authInfo();
        QCOMPARE(parse(c, "{\"success\":true}", 1).state, State::Error);
        QCOMPARE(parse(c, "not json", 0).state, State::Error);
        QCOMPARE(parse(c, "{\"success\":true}\n" + QByteArray(kMaxOutputBytes, ' '), 0).state, State::Error);
        const Reply r = parse(c, "{\"error\":\"a\\u001b[2J" + QByteArray(2000, 'x') + "\"}", 1);
        QVERIFY(r.message.size() <= 500 && !r.message.contains(QChar(0x1b)));
        QVERIFY(parse(c, R"({"error":"app not found"})", 1).message.endsWith("Check the store country."));
    }
};

QTEST_GUILESS_MAIN(IpaToolTest)
#include "ipatool_test.moc"
