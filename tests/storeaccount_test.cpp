// SPDX-License-Identifier: GPL-3.0-or-later
#include "log.h"
#include "store_fixture.h"

using State = StoreAccount::State;
using Ownership = StoreAccount::Ownership;

class StoreAccountTest : public QObject {
    Q_OBJECT
private slots:
    void readsEveryPageAndKeepsTheAccountOutOfTheLog() {
        StoreFixture f;
        f.on("list-purchases", "if [ $page = 1 ]; then " + page("{\"id\":7,\"bundleID\":\"x.y\"}", 101) + "; else "
                                   + page("{\"id\":1,\"bundleID\":\"a.b\"}", 101) + "; fi");
        StoreAccount account(f.options());
        account.check();
        QTRY_VERIFY(!account.busy());
        QCOMPARE(account.state(), State::SignedIn);
        QVERIFY(account.ownedListComplete());
        QCOMPARE(account.ownership(f.app()), Ownership::Owned);
        QCOMPARE(account.ownership(f.app(2)), Ownership::NotOwned);
        QFile log(LauncherLog::path());
        QVERIFY(log.open(QIODevice::ReadOnly));
        QVERIFY(!log.readAll().contains("someone@"));
    }
    void anIncompleteListLeavesOwnershipUnknown_data() {
        QTest::addColumn<QByteArray>("second");
        QTest::newRow("page fails") << QByteArray("exit 1");
        QTest::newRow("page is empty") << page("", 201);
    }
    void anIncompleteListLeavesOwnershipUnknown() {
        QFETCH(QByteArray, second);
        StoreFixture f;
        f.on("list-purchases", "[ $page = 1 ] && " + page("{\"id\":7,\"bundleID\":\"x.y\"}", 101) + " || " + second);
        StoreAccount account(f.options());
        account.check();
        QTRY_VERIFY(!account.busy());
        QCOMPARE(account.state(), State::SignedIn);
        QCOMPARE(account.ownership(f.app(7)), Ownership::Owned);
        QCOMPARE(account.ownership(f.app()), Ownership::Unknown);
        QVERIFY(account.whyNot(f.app()).contains("not known whether you own"));
    }
    void eachPlatformHasItsOwnList_data() {
        QTest::addColumn<QString>("fails"); QTest::addColumn<QStringList>("missing");
        QTest::newRow("both read") << "none" << QStringList();
        QTest::newRow("the Mac list fails") << "macos" << QStringList{"Mac"};
        QTest::newRow("the iPad list fails") << "ipad" << QStringList{"iPad"};
    }
    void eachPlatformHasItsOwnList() {
        QFETCH(QString, fails); QFETCH(QStringList, missing);
        StoreFixture f;
        f.on("list-purchases", "[ $3 = " + fails.toUtf8() + " ] && exit 1\nif [ $3 = ipad ]; then "
                                   + page("{\"id\":1,\"bundleID\":\"a.b\"}", 1) + "; else "
                                   + page("{\"id\":2,\"bundleID\":\"c.d\"}", 1) + "; fi");
        StoreAccount account(f.options());
        account.check();
        QTRY_VERIFY(!account.busy());
        QCOMPARE(account.state(), State::SignedIn);
        QCOMPARE(account.incompleteLists(), missing);
        for (const bool mac : {false, true}) {
            const Ownership without = missing.contains(mac ? "Mac" : "iPad") ? Ownership::Unknown : Ownership::NotOwned;
            auto own = f.app(mac ? 2 : 1), other = f.app(mac ? 1 : 2);
            if (mac) own.platform = other.platform = StoreSearch::Platform::Mac;
            QCOMPARE(account.ownership(own), without == Ownership::Unknown ? without : Ownership::Owned);
            QCOMPARE(account.ownership(other), without); // owned on the other platform only
        }
    }
    void whyAnAppCannotBeInstalled() {
        StoreFixture f;
        StoreAccount account(f.options());
        QCOMPARE(account.whyNot(f.app()), QString("Sign in first."));
        account.check();
        QTRY_VERIFY(!account.busy());
        auto app = f.app();
        QCOMPARE(account.whyNot(app), QString());
        app.price = 1;
        QVERIFY(account.whyNot(app).contains("not free"));
        app.price.reset();
        QVERIFY(account.whyNot(app).contains("unknown"));
        app.kind = StoreSearch::Kind::Mac;
        app.platform = StoreSearch::Platform::Mac;
        QVERIFY(account.whyNot(app).contains("unknown")); // the same rules as for an iPad app
        app.price = 0;
        QCOMPARE(account.whyNot(app), QString());
    }
    void oneOperationAtATimeAndCancel() {
        StoreFixture f;
        auto options = f.options();
        std::function<void(const QString &)> answer;
        QObject *context = nullptr;
        options.keyring = [&](QObject *c, std::function<void(const QString &)> done) { context = c; answer = done; };
        f.on("auth", "echo '{\"error\":\"the item could not be found in the keyring\"}'; exit 1");
        StoreAccount account(options);
        account.check();
        account.signIn(); // refused: the check runs
        QVERIFY(!answer);
        QTRY_VERIFY(!account.busy());
        QCOMPARE(account.state(), State::NotSignedIn);
        account.signIn();
        account.check();
        QCOMPARE(f.calls().count("auth info"), 1);
        answer("no service");
        QVERIFY(!account.busy() && account.state() == State::NoKeyring);
        account.signIn();
        QPointer<QObject> pending = context;
        account.cancel();
        QVERIFY(!account.busy());
        QVERIFY(!pending); // gone at once: the keyring's answer goes nowhere
        account.signIn();
        answer({});
        QCOMPARE(account.state(), State::NotSignedIn); // no longer NoKeyring
        f.on("auth", "exec sleep 60");
        account.check();
        account.cancel();
        QVERIFY(!account.busy() && account.state() == State::Unknown);
        options.runner.tool = f.dir.filePath("absent");
        StoreAccount missing(options);
        missing.check();
        QCOMPARE(missing.state(), State::ToolMissing);
    }
};
QTEST_MAIN(StoreAccountTest)
#include "storeaccount_test.moc"
