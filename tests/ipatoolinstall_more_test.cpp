// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipatool_release_fixture.h"
#include <QScopeGuard>
#include <csignal>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static void touch(const QString &path, const QByteArray &data = {}) {
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) f.write(data);
}

static void makeOld(const QString &path) {
    const timespec old{::time(nullptr) - 2 * 24 * 3600, 0};
    const timespec times[2]{old, old};
    ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, AT_SYMLINK_NOFOLLOW);
}

class IpaToolInstallMoreTest : public QObject {
    Q_OBJECT
private slots:
    void aReceiverThatStartsAgainDoesNotEraseTheError() {
        Server server; QTemporaryDir data;
        Options o = server.options(data.path());
        o.maxBytes = 10;
        Installer installer(o);
        QStringList seen;
        int calls = 0;
        connect(&installer, &Installer::finished, &installer, [&] {
            QString error;
            if (++calls == 1) installer.start(&error);
        });
        connect(&installer, &Installer::finished, &installer, [&](const QString &error) { seen << error; });
        QString error;
        QVERIFY(installer.start(&error));
        QTRY_COMPARE(seen.size(), 2);
        QVERIFY2(seen[0].contains("too large"), qPrintable("got: " + seen[0]));
    }
    void refusedBeforeAnyRequest() {
        Server server; QTemporaryDir data;
        Options o = server.options(data.path());
        o.arch.clear();
        QVERIFY(install(o).contains("unsupported"));
        o = server.options(data.path());
        o.diskCheck = [](const QString &, qint64) { return QString("disk is full"); };
        QCOMPARE(install(o), QString("disk is full"));
        QVERIFY(server.paths.isEmpty() && below(data.path()).isEmpty());
    }
    void cancelAndStallLeaveNothing() {
        Server server; QTemporaryDir data;
        server.stall = true;
        {
            Installer installer(server.options(data.path()));
            QSignalSpy spy(&installer, &Installer::finished);
            QString error;
            QVERIFY(installer.start(&error));
            QTRY_COMPARE(server.paths.size(), 2);
            QVERIFY(!below(data.path()).isEmpty());
            installer.cancel();
            QCOMPARE(below(data.path()), QStringList());
            QVERIFY(spy.isEmpty());
        }
        Options o = server.options(data.path());
        o.stallMs = 300;
        QVERIFY(install(o).contains("progress"));
        QCOMPARE(below(data.path()), QStringList());
    }
    void unpackedSizeIsCapped() {
        Server server; QTemporaryDir data;
        Options o = server.options(data.path());
        o.maxUnpackedBytes = 4;
        QVERIFY(install(o).contains("too large"));
        QCOMPARE(below(data.path()), QStringList());
    }
    void cancelDuringTarLeavesNothing() {
        Server server; // makes its archive with the real tar
        QTemporaryDir data, bin;
        touch(bin.filePath("tar"), "#!/bin/sh\nprintf partial\necho $$ > \"$0.pid\"\nexec sleep 60\n");
        QFile::setPermissions(bin.filePath("tar"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([path] { qputenv("PATH", path); });
        qputenv("PATH", QFile::encodeName(bin.path()) + ":" + path);
        Installer installer(server.options(data.path()));
        QSignalSpy spy(&installer, &Installer::finished);
        QString error;
        QVERIFY(installer.start(&error));
        QFile pid(bin.filePath("tar.pid"));
        QTRY_VERIFY(pid.size() > 1);
        QVERIFY(pid.open(QIODevice::ReadOnly));
        const pid_t fake = pid.readAll().trimmed().toInt();
        installer.cancel();
        QVERIFY(fake > 0 && ::kill(fake, 0) != 0);
        QCOMPARE(below(data.path()), QStringList());
        QVERIFY(spy.isEmpty());
    }
    void oldLeftoversAreRemovedWithoutFollowingLinks() {
        Server server; QTemporaryDir data, outside;
        const QString tools = data.path() + "/tools";
        touch(outside.filePath("keep"));
        for (const char *name : {".ipatool-old", ".ipatool-young", "other-old"}) QVERIFY(QDir().mkpath(tools + "/" + name));
        touch(tools + "/.ipatool-old/archive.tar.gz", "x");
        QVERIFY(QFile::link(outside.path(), tools + "/.ipatool-old/link"));
        QVERIFY(QFile::link(outside.path(), tools + "/.ipatool-link"));
        for (const char *name : {".ipatool-old", "other-old", ".ipatool-link"}) makeOld(tools + "/" + name);
        makeOld(outside.path());
        QCOMPARE(install(server.options(data.path())), QString());
        QCOMPARE(below(tools), QStringList({".ipatool-link", ".ipatool-young", "ipatool-2.8.3", "other-old"}));
        QVERIFY(QFile::exists(outside.filePath("keep")));
    }
};

QTEST_GUILESS_MAIN(IpaToolInstallMoreTest)
#include "ipatoolinstall_more_test.moc"
