// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "store_fixture.h"
#include "storesession.h"
#include <QJsonArray>
#include <QJsonObject>
#include <fcntl.h>
#include <sys/stat.h>

using Stage = StoreSession::Stage;

struct Session : StoreFixture {
    std::unique_ptr<StoreSession> session;
    QList<StoreSession::Result> results;
    QString error;
    void open(const StoreOptions &o) {
        session = std::make_unique<StoreSession>(o);
        QObject::connect(session.get(), &StoreSession::finished, session.get(), [this](const StoreSession::Result &r) { results << r; });
        session->account()->check();
        QTRY_VERIFY(!session->busy());
    }
    StoreSession::Result get(const StoreSearch::App &a = app()) {
        results.clear();
        if (!session->install(a, "us", true, &error)) return {Stage::Lookup, error};
        [this] { QTRY_COMPARE_WITH_TIMEOUT(results.size(), 1, 20000); }();
        return results.value(0);
    }
};

class StoreSessionTest : public QObject {
    Q_OBJECT
private slots:
    void getsAFreeApp() {
        Session s; s.open(s.options());
        QVERIFY(!s.session->install(s.app(), "us", false, &s.error)); // not confirmed
        QCOMPARE(s.requests, 0);
        const auto result = s.get();
        QCOMPARE(result.error, QString());
        QVERIFY(result.stage == Stage::Done && result.acquired);
        QVERIFY(s.calls().contains("\npurchase -b a.b --platform ipad"));
        QVERIFY(QFileInfo::exists(s.prefix + "/Applications/A.app/A"));
        QCOMPARE(s.downloads(), QStringList());
    }
    void getsAMacApp_data() {
        QTest::addColumn<int>("cryptid"); QTest::addColumn<QString>("says"); QTest::addColumn<bool>("universal");
        const QString works = "Double-click it among the imported apps to start it";
        QTest::newRow("can be started") << 0 << works << false;
        QTest::newRow("recorded as blocked") << 1 << "cannot be started: It is protected by FairPlay" << false;
        QTest::newRow("the Mac version of an app for iPad and Mac") << 0 << works << true;
    }
    void getsAMacApp() {
        QFETCH(int, cryptid); QFETCH(QString, says); QFETCH(bool, universal);
        Session s;
        s.kind = universal ? "software" : "mac-software";
        if (universal) s.devices = "[\"MacDesktop-MacDesktop\"]";
        const QString contents = s.dir.filePath("mac/A.app/Contents");
        QVERIFY(put(contents + "/Info.plist", "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key>"
                                              "<string>A</string></dict></plist>"));
        QVERIFY(put(contents + "/MacOS/A", image(cryptid, 0x01000007))); // x86_64 runs on both hosts
        QVERIFY(makePkg(s.dir.filePath("mac"), s.tool + ".pkg"));
        s.on("download", "cp \"$0.pkg\" \"$folder/a.pkg\"; sleep 1; echo \"{\\\"output\\\":\\\"$folder/a.pkg\\\",\\\"success\\\":true}\"");
        QList<qint64> needed, arrived;
        auto options = s.options();
        options.diskCheck = [&](const QString &, qint64 bytes) { needed << bytes; return QString(); };
        s.open(options);
        auto mac = s.app();
        if (universal) mac.size.reset(); // as the parser leaves it
        mac.kind = StoreSearch::Kind::Mac;
        mac.platform = StoreSearch::Platform::Mac;
        QList<qint64> totals;
        connect(s.session.get(), &StoreSession::progress, this, [&](qint64 bytes, qint64 total) { arrived << bytes; totals << total; });
        const auto result = s.get(mac);
        QVERIFY2(result.stage == Stage::Done && result.acquired, qPrintable(result.error));
        QVERIFY2(result.text().contains(says), qPrintable(result.text()));
        const auto record = LauncherCore::loadCatalog(s.prefix).value("apps").toArray().first().toObject();
        QCOMPARE(record.value("bundle").toString(), QString("Applications/A.app"));
        QCOMPARE(record.contains("blocked"), cryptid != 0);
        QVERIFY(s.calls().contains("\npurchase -b a.b --platform macos"));
        QVERIFY(s.calls().contains("--platform macos -o "));
        QVERIFY(!totals.isEmpty());
        QCOMPARE(totals.count(0), totals.size());
        // Before the purchase: five times the size; of an unknown one only the reserve, and then as much as has arrived.
        QCOMPARE(needed.value(0, -1), universal ? 0 : 5000);
        QCOMPARE(needed.contains(arrived.value(0)), universal);
    }
    void getsAnIPhoneApp() {
        Session s; s.open(s.options());
        auto phone = s.app();
        phone.platform = StoreSearch::Platform::IPhone;
        const auto result = s.get(phone);
        QVERIFY2(result.stage == Stage::Done, qPrintable(result.error));
        QCOMPARE(result.text(), QString("Installed, but it cannot be started: ") + result.blocked);
        QVERIFY(s.calls().contains("\npurchase -b a.b --platform iphone"));
        QVERIFY(s.calls().contains("--platform iphone -o "));
        const auto record = LauncherCore::loadCatalog(s.prefix).value("apps").toArray().first().toObject();
        QVERIFY(record.value("blocked").toString().size() > 0);
    }
    void anOwnedAppIsOnlyDownloaded() {
        Session s;
        s.on("list-purchases", page("{\"id\":1,\"bundleID\":\"a.b\"}", 1));
        s.price = "5";
        s.open(s.options());
        auto paid = s.app(); paid.price = 5;
        const auto result = s.get(paid);
        QVERIFY2(result.stage == Stage::Done && !result.acquired, qPrintable(result.error));
        QVERIFY(!s.calls().contains("\npurchase"));
    }
    void nothingIsBought_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"paid", "no price", "list fails", "price changed", "price gone", "lookup says mac", "lookup says iPad", "no room", "no room for a Mac app"})
            QTest::newRow(how) << QString(how);
    }
    void nothingIsBought() {
        QFETCH(QString, how);
        Session s;
        auto app = s.app();
        if (how == "paid") app.price = 1;
        if (how == "no price") app.price.reset();
        if (how == "lookup says iPad" || how == "no room for a Mac app")
            app.kind = StoreSearch::Kind::Mac, app.platform = StoreSearch::Platform::Mac;
        if (how == "no room for a Mac app") s.kind = "mac-software";
        if (how == "price changed") s.price = "0.99";
        if (how == "price gone") s.price = "null";
        if (how == "lookup says mac") s.kind = "mac-software"; // the search had said iPad
        if (how == "list fails") s.on("list-purchases", "exit 1");
        auto options = s.options();
        const qint64 full = how == "no room" ? 4000 : 5000;
        if (how.startsWith("no room")) options.diskCheck = [full](const QString &, qint64 needed) { return needed == full ? "no room" : QString(); };
        s.open(options);
        const auto result = s.get(app);
        QVERIFY(result.stage == Stage::Lookup && !result.error.isEmpty());
        // else refused before anything starts
        QCOMPARE(s.requests, how.startsWith("price") || how.startsWith("no room") || how.startsWith("lookup") ? 1 : 0);
        QVERIFY(!s.calls().contains("\npurchase") && !s.calls().contains("\ndownload"));
    }
    void anyIncompleteListStopsEveryPurchase_data() {
        QTest::addColumn<QString>("fails");
        for (const char *list : {"ipad", "macos", "iphone"}) QTest::newRow(list) << QString(list);
    }
    void anyIncompleteListStopsEveryPurchase() {
        QFETCH(QString, fails);
        using P = StoreSearch::Platform;
        Session s;
        s.on("list-purchases", "[ $3 = " + fails.toUtf8() + " ] && exit 1\n" + page("", 0));
        s.open(s.options());
        for (const P platform : {P::IPad, P::Mac, P::IPhone}) {
            auto app = s.app();
            app.platform = platform;
            if (platform == P::Mac) app.kind = StoreSearch::Kind::Mac;
            QCOMPARE(s.session->account()->ownership(app), StoreAccount::Ownership::Unknown);
            QVERIFY(!s.session->install(app, "us", true, &s.error));
        }
        QCOMPARE(s.requests, 0);
        QVERIFY(!s.calls().contains("\npurchase"));
    }
    void failureOrCancelAtEachStage_data() {
        QTest::addColumn<QString>("how"); QTest::addColumn<bool>("cancel"); QTest::addColumn<int>("stage");
        for (const bool cancel : {false, true}) {
            const QByteArray kind = cancel ? "cancel " : "fail ";
            QTest::newRow((kind + "purchase").constData()) << "purchase" << cancel << int(Stage::Purchase);
            QTest::newRow((kind + "download").constData()) << "download" << cancel << int(Stage::Download);
            QTest::newRow((kind + "import").constData()) << "import" << cancel << int(Stage::Import);
        }
        QTest::newRow("unknown size fills the disk") << "size" << false << int(Stage::Download);
        QTest::newRow("cancel from progress") << "progress" << true << int(Stage::Download);
    }
    void failureOrCancelAtEachStage() {
        QFETCH(QString, how); QFETCH(bool, cancel); QFETCH(int, stage);
        Session s;
        auto options = s.options();
        if (how == "purchase" || how == "download") s.on(how, cancel ? "exec sleep 60" : "exit 1");
        if (how == "size" || how == "progress") { // the size is unknown and the download keeps growing
            s.size = "null";
            s.on("download", "while :; do echo x >> \"$folder/a.part\"; sleep 0.1; done");
            if (how == "size") options.diskCheck = [](const QString &, qint64 needed) { return needed ? "no room" : QString(); };
        }
        if (how == "import" && !cancel) s.on("download", "echo x > \"$folder/a\"; echo \"{\\\"output\\\":\\\"$folder/a\\\",\\\"success\\\":true}\"");
        if (how == "import" && cancel)
            options.unpacked = [&] { QMetaObject::invokeMethod(s.session.get(), &StoreSession::cancel, Qt::BlockingQueuedConnection); };
        s.open(options);
        if (how == "progress") connect(s.session.get(), &StoreSession::progress, this, [&] { s.session->cancel(); });
        if (cancel && how != "import" && how != "progress")
            connect(s.session.get(), &StoreSession::stageChanged, this, [&] {
                if (int(s.session->stage()) == stage) QTimer::singleShot(200, s.session.get(), &StoreSession::cancel);
            });
        const auto result = s.get();
        QCOMPARE(int(result.stage), stage);
        QCOMPARE(result.cancelled, cancel);
        QCOMPARE(result.acquired, how != "purchase");
        QCOMPARE(result.text().contains("now belongs to your Apple account"), how != "purchase");
        QVERIFY(!s.session->busy());
        // After a purchase that may or may not have gone through, nothing counts as not owned until the next check.
        using Ownership = StoreAccount::Ownership;
        QCOMPARE(s.session->account()->ownership(s.app()), how == "purchase" ? Ownership::Unknown : Ownership::Owned);
        QCOMPARE(s.session->account()->ownership(s.app(2)), how == "purchase" ? Ownership::Unknown : Ownership::NotOwned);
        auto macApp = s.app(2); // one ID, one licence: the purchase may have been of the Mac app too
        macApp.kind = StoreSearch::Kind::Mac;
        macApp.platform = StoreSearch::Platform::Mac;
        QCOMPARE(s.session->account()->ownership(macApp), how == "purchase" ? Ownership::Unknown : Ownership::NotOwned);
        if (how == "purchase") {
            QVERIFY(!s.session->install(s.app(), "us", true, &s.error));
            s.session->account()->check();
            QTRY_VERIFY(!s.session->busy());
            QCOMPARE(s.session->account()->ownership(s.app()), Ownership::NotOwned);
        }
        QCOMPARE(s.downloads(), QStringList());
        QVERIFY(!QFileInfo::exists(s.prefix + "/Applications/A.app"));
    }
    void oldDownloadsAreRemoved() {
        Session s;
        const QString left = s.dir.filePath(".store-download-old");
        QVERIFY(put(left + "/a.ipa", "x"));
        const timespec old[2] = {{1000, 0}, {1000, 0}};
        QCOMPARE(::utimensat(AT_FDCWD, QFile::encodeName(left).constData(), old, 0), 0);
        s.open(s.options());
        QVERIFY(!QFileInfo::exists(left));
    }
};
QTEST_MAIN(StoreSessionTest)
#include "storesession_test.moc"
