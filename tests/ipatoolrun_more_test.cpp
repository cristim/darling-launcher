// SPDX-License-Identifier: GPL-3.0-or-later
// The keyring check against a fake service on a private bus, and a download that ipatool does in parts.
#include "ipatoolrun.h"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>
#include <sys/prctl.h>

using namespace IpaTool;

struct FakeService : QDBusVirtualObject {
    bool silent = false, listFails = false;
    QStringList calls;
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &m, const QDBusConnection &bus) override {
        QString call = m.interface() + "." + m.member() + "(" + m.signature() + ") " + m.path();
        if (m.member() == "Get") call += " " + m.arguments().value(0).toString() + " " + m.arguments().value(1).toString();
        if (m.member() == "OpenSession") call += " " + m.arguments().value(0).toString();
        calls << call;
        if (silent) return true; // taken, never answered
        if (m.member() == "OpenSession")
            bus.send(m.createReply({QVariant::fromValue(QDBusVariant(QString())),
                                    QVariant::fromValue(QDBusObjectPath("/org/freedesktop/secrets/session/1"))}));
        else if (m.member() == "Get" && listFails)
            bus.send(m.createErrorReply("org.freedesktop.DBus.Error.Failed", "no"));
        else if (m.member() == "Get")
            bus.send(m.createReply(QVariant::fromValue(QDBusVariant(QVariant::fromValue(QList<QDBusObjectPath>())))));
        else
            bus.send(m.createReply());
        return true;
    }
};

class IpaToolRunMoreTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QProcess daemon; // knows no service directories, so it can start no real keyring
    QString address;

    // What the check says; "no answer" when it says nothing in five seconds.
    QString check() {
        QObject context;
        QString result = "no answer";
        secretServiceCheck(address, 2000)(&context, [&](const QString &error) { result = error; });
        static_cast<void>(QTest::qWaitFor([&] { return result != "no answer"; }, 5000));
        return result;
    }

private slots:
    void initTestCase() {
        QFile config(dir.filePath("bus.conf"));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write("<busconfig><type>session</type><listen>unix:dir=" + QFile::encodeName(dir.path()) + "</listen>"
                     "<auth>EXTERNAL</auth><policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>"
                     "<allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>\n");
        config.close();
        daemon.setChildProcessModifier([] { ::prctl(PR_SET_PDEATHSIG, SIGKILL); }); // also when this test is killed
        daemon.start("dbus-daemon", {"--config-file=" + config.fileName(), "--nofork", "--print-address=1"});
        QVERIFY2(daemon.waitForStarted(), "dbus-daemon is needed for this test");
        QVERIFY(daemon.waitForReadyRead());
        address = QString::fromUtf8(daemon.readLine()).trimmed();
        QVERIFY(address.startsWith("unix:"));
    }
    void cleanupTestCase() {
        daemon.kill();
        daemon.waitForFinished();
    }
    void keyringCheck() {
        QVERIFY(check().contains("ServiceUnknown"));
        QDBusConnection bus = QDBusConnection::connectToBus(address, "fake-service");
        FakeService fake;
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/secrets", &fake, QDBusConnection::SubPath));
        QVERIFY(bus.registerService("org.freedesktop.secrets"));
        const QStringList all{"org.freedesktop.Secret.Service.OpenSession(sv) /org/freedesktop/secrets plain",
                              "org.freedesktop.DBus.Properties.Get(ss) /org/freedesktop/secrets"
                              " org.freedesktop.Secret.Service Collections",
                              "org.freedesktop.Secret.Session.Close() /org/freedesktop/secrets/session/1"};
        QCOMPARE(check(), QString());
        QTRY_COMPARE(fake.calls, all);
        fake.calls.clear();
        fake.listFails = true;
        QVERIFY(check().contains("Secret Service"));
        QTRY_COMPARE(fake.calls, all); // the session is closed all the same
        fake.silent = true;
        QVERIFY(check().contains("Secret Service"));
        QDBusConnection::disconnectFromBus("fake-service");
    }
    void aDownloadInPartsIsNotAStall() {
        QTemporaryDir staging;
        StoreSearch::App app;
        app.id = 1;
        app.bundleId = "a.b";
        app.price = 0;
        Command download;
        QString error;
        QVERIFY(Command::download(app, Platform::IPad, false, staging.path(), &download, &error));
        // Part after part grows in a folder and is removed: 3 s in all, the limit is 1.5 s.
        QFile tool(dir.filePath("tool"));
        QVERIFY(tool.open(QIODevice::WriteOnly));
        tool.write("#!/bin/sh\ncd '" + QFile::encodeName(staging.path()) + "'\nmkdir a.ipa.tmp.ipatool-parts\n"
                   "for part in 1 2 3; do\n  for i in 1 2 3 4; do echo x >> a.ipa.tmp.ipatool-parts/$part; sleep 0.25; done\n"
                   "  rm a.ipa.tmp.ipatool-parts/$part\ndone\n"
                   "echo '{\"output\":\"" + QFile::encodeName(staging.filePath("a.ipa")) + "\",\"success\":true}'\n");
        tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        tool.close();
        Runner runner({tool.fileName(), 20000, 1500, 50});
        QList<Reply> replies;
        connect(&runner, &Runner::finished, this, [&](const Reply &reply) { replies << reply; });
        Reply failure;
        QVERIFY(runner.start(download, &failure));
        QTRY_COMPARE_WITH_TIMEOUT(replies.size(), 1, 20000);
        QCOMPARE(replies[0].message, QString());
        QCOMPARE(replies[0].state, State::Ready);
    }
};

QTEST_GUILESS_MAIN(IpaToolRunMoreTest)
#include "ipatoolrun_more_test.moc"
