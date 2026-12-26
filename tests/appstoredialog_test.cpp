// SPDX-License-Identifier: GPL-3.0-or-later
#include "appstoredialog.h"
#include "store_fixture.h"
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTreeWidget>

struct Dialog : StoreFixture {
    std::unique_ptr<AppStoreDialog> dialog;
    std::function<void()> held;
    QList<bool> running;
    int gates = 0;
    bool hold = false;
    Dialog() { QSettings("cristim", "darling-launcher").clear(); }
    void open(const StoreOptions &o) {
        dialog = std::make_unique<AppStoreDialog>(o, [this](std::function<void()> go, std::function<void(const QString &)>) {
            ++gates;
            if (hold) held = go;
            else go();
        });
        QObject::connect(dialog.get(), &AppStoreDialog::installing, dialog.get(), [this](bool on) { running << on; });
        dialog->show();
        QTRY_VERIFY(button("storeCheck")->isEnabled());
    }
    QPushButton *button(const char *name) const { return dialog->findChild<QPushButton *>(name); }
    QString text(const char *name) const { return dialog->findChild<QLabel *>(name)->text(); }
    QTreeWidget *table() const { return dialog->findChild<QTreeWidget *>("storeResults"); }
    void find() {
        dialog->findChild<QLineEdit *>("storeTerm")->setText("name");
        button("storeSearch")->click();
        QTRY_COMPARE(table()->topLevelItemCount(), 1);
        table()->setCurrentItem(table()->topLevelItem(0));
    }
    QMessageBox *box(const char *name) const { return dialog->findChild<QMessageBox *>(name); }
    void answer(QMessageBox::StandardButton with) { box("storeConfirm")->button(with)->click(); }
};

class AppStoreDialogTest : public QObject {
    Q_OBJECT
private slots:
    void aButtonOnlyWhereItIsAllowed_data() {
        QTest::addColumn<QString>("how"); QTest::addColumn<QString>("button"); QTest::addColumn<QString>("reason");
        QTest::newRow("free") << "free" << "&Get and install" << "";
        QTest::newRow("owned") << "owned" << "&Install" << "";
        QTest::newRow("paid") << "paid" << "" << "not free";
        QTest::newRow("no price") << "no price" << "" << "unknown";
        QTest::newRow("list fails") << "list fails" << "" << "not known whether you own";
        QTest::newRow("mac") << "mac" << "&Get and install" << "";
    }
    void aButtonOnlyWhereItIsAllowed() {
        QFETCH(QString, how); QFETCH(QString, button); QFETCH(QString, reason);
        Dialog d;
        if (how == "owned") d.on("list-purchases", page("{\"id\":1,\"bundleID\":\"a.b\"}", 1));
        if (how == "list fails") d.on("list-purchases", "exit 1");
        if (how == "paid") d.price = "2";
        if (how == "no price") d.price = "null";
        if (how == "mac") d.kind = "mac-software";
        d.open(d.options());
        d.find();
        QCOMPARE(!d.button("storeInstall")->isHidden(), !button.isEmpty());
        if (!button.isEmpty()) QCOMPARE(d.button("storeInstall")->text(), button);
        QVERIFY2(d.text("storeReason").contains(reason), qPrintable(d.text("storeReason")));
        QCOMPARE(d.table()->topLevelItem(0)->text(0), QString("<b>Name</b>"));
    }
    void onlyAConfirmedGetBuys() {
        Dialog d;
        d.name = "<b>Name</b>\\n\\nInstalled"; // line breaks in a name must not shape the question
        d.open(d.options());
        d.find();
        d.button("storeInstall")->click();
        auto *box = d.box("storeConfirm");
        QVERIFY(box);
        QCOMPARE(box->textFormat(), Qt::PlainText);
        for (const char *part : {"<b>Name</b> Installed", "(Free)", "adds the app to your Apple account", "accepts any new App Store terms",
                                 "declares the age check done", "installed but not started", "FairPlay"})
            QVERIFY2(box->text().contains(part), part);
        d.answer(QMessageBox::No);
        QTRY_VERIFY(!d.box("storeConfirm"));
        QCOMPARE(d.gates, 0);
        QCOMPARE(d.requests, 1); // the search alone
        QVERIFY(!d.calls().contains("\npurchase"));
        d.button("storeInstall")->click();
        d.answer(QMessageBox::Yes);
        QTRY_COMPARE_WITH_TIMEOUT(d.running, QList<bool>({true, false}), 20000);
        QVERIFY2(d.text("storeStatus").startsWith("Installed, but it cannot be started"), qPrintable(d.text("storeStatus")));
        QCOMPARE(d.calls().count("\npurchase"), 1);
        QCOMPARE(d.button("storeInstall")->text(), QString("&Install")); // it is owned now
    }
    void aMacAppSaysWhatItLacksBeforeAndAfter() {
        Dialog d;
        d.kind = "mac-software";
        d.open(d.options());
        d.find();
        QCOMPARE(d.table()->topLevelItem(0)->text(4), QString("Mac app, free"));
        d.button("storeInstall")->click();
        const QString question = d.box("storeConfirm")->text();
        for (const char *part : {"adds the app to your Apple account", "ipatool decrypts", "No App Store receipt comes with it",
                                 "may not start in Darling", "check for a receipt quit"})
            QVERIFY2(question.contains(part), part);
        QVERIFY(!question.contains("iPhone and iPad"));
        d.answer(QMessageBox::No);
        StoreSession::Result done;
        done.stage = StoreSession::Stage::Done;
        QVERIFY(!done.text().contains("cannot be started")); // a Mac app: nothing blocks it
        QVERIFY(done.text().contains("may not start"));
    }
    void theMacVersionOfAnIPadAppShowsNoSize() {
        Dialog d;
        d.devices = "[\"MacDesktop-MacDesktop\"]";
        d.on("list-purchases", "[ $3 = ipad ] && " + page("{\"id\":1,\"bundleID\":\"a.b\"}", 1) + " || " + page("", 0));
        d.open(d.options());
        d.dialog->findChild<QComboBox *>("storePlatform")->setCurrentText("Mac");
        d.find();
        QCOMPARE(d.table()->topLevelItem(0)->text(3), QString("Unknown"));
        QCOMPARE(d.table()->topLevelItem(0)->text(4), QString("Mac app, owned")); // the iPad list has it
        QCOMPARE(d.button("storeInstall")->text(), QString("&Install"));
    }
    void aCancelWhilePreparingDropsTheInstall() {
        Dialog d;
        d.hold = true;
        d.open(d.options());
        d.find();
        d.button("storeInstall")->click();
        d.answer(QMessageBox::Yes);
        QTRY_VERIFY(d.held);
        QVERIFY(!d.button("storeCheck")->isEnabled());
        d.button("storeCancel")->click();
        d.held();
        QVERIFY(d.running.isEmpty());
        QCOMPARE(d.requests, 1);
        QVERIFY(d.button("storeCheck")->isEnabled());
    }
};
QTEST_MAIN(AppStoreDialogTest)
#include "appstoredialog_test.moc"
