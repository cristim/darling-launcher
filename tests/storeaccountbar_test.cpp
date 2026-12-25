// SPDX-License-Identifier: GPL-3.0-or-later
#include "store_fixture.h"
#include "storeaccountbar.h"
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>

struct Bar {
    StoreAccount account;
    StoreAccountBar bar{&account};
    explicit Bar(const StoreOptions &options) : account(options) {
        QSettings("cristim", "darling-launcher").clear();
        bar.show();
        account.check();
        QTRY_VERIFY(!account.busy());
    }
    QPushButton *button(const char *name) const { return bar.findChild<QPushButton *>(name); }
    QMessageBox *notice() const { return bar.findChild<QMessageBox *>("storeNotice"); }
    QLabel *line() const { return bar.findChild<QLabel *>("storeAccount"); }
};

class StoreAccountBarTest : public QObject {
    Q_OBJECT
private slots:
    void lineAndButtons_data() {
        QTest::addColumn<QByteArray>("auth"); QTest::addColumn<QString>("expected"); QTest::addColumn<bool>("signIn");
        const auto error = [](const QByteArray &text) { return "echo '{\"error\":\"" + text + "\"}'; exit 1"; };
        QTest::newRow("signed in") << QByteArray() << "Signed in as someone@" << false;
        QTest::newRow("not signed in") << error("it could not be found in the keyring") << "Not signed in." << true;
        QTest::newRow("unknown error") << error("<b>odd</b>") << "reported an error. <b>odd</b>" << true;
        QTest::newRow("no keyring") << error("keychain passphrase is required") << "No desktop keyring." << true;
        QTest::newRow("tool missing") << QByteArray("missing") << "is not installed" << false;
    }
    void lineAndButtons() {
        QFETCH(QByteArray, auth); QFETCH(QString, expected); QFETCH(bool, signIn);
        StoreFixture f;
        auto options = f.options();
        if (auth == "missing") options.runner.tool = f.dir.filePath("absent");
        else if (!auth.isEmpty()) f.on("auth", auth);
        Bar b(options);
        QVERIFY2(b.line()->text().contains(expected), qPrintable(b.line()->text()));
        if (auth == "missing") QCOMPARE(b.line()->text(), QString("ipatool, which signs in and downloads, is not installed or cannot be started."));
        if (expected == "Not signed in.") QCOMPARE(b.line()->text(), expected); // nothing of the tool's own text
        QCOMPARE(b.line()->textFormat(), Qt::PlainText);
        QCOMPARE(!b.button("storeSignIn")->isHidden(), signIn);
        QCOMPARE(!b.button("storeFetch")->isHidden(), auth == "missing");
        b.bar.setBlocked(true);
        QVERIFY(!b.button("storeCheck")->isEnabled());
    }
    void theNoticeComesBeforeTheFirstSignIn() {
        StoreFixture f;
        auto options = f.options();
        int asked = 0;
        options.keyring = [&](QObject *, std::function<void(const QString &)> done) { ++asked; done({}); };
        f.on("auth", "echo '{\"error\":\"it could not be found in the keyring\"}'; exit 1");
        Bar b(options);
        b.button("storeSignIn")->click();
        QVERIFY(b.notice()->text().contains("presents itself to Apple as a Mac"));
        QVERIFY(b.notice()->text().contains("keeps your password in the desktop keyring"));
        b.notice()->button(QMessageBox::No)->click();
        QCOMPARE(asked, 0);
        QTRY_VERIFY(!b.notice());
        b.button("storeSignIn")->click();
        b.notice()->button(QMessageBox::Yes)->click();
        QCOMPARE(asked, 1);
        QTRY_VERIFY(!b.notice());
        b.button("storeSignIn")->click(); // not again
        QVERIFY(!b.notice());
        QCOMPARE(asked, 2);
    }
};
QTEST_MAIN(StoreAccountBarTest)
#include "storeaccountbar_test.moc"
