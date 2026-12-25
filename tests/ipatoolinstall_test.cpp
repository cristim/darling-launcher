// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipatool_release_fixture.h"

using namespace IpaToolInstall;

class IpaToolInstallTest : public QObject {
    Q_OBJECT
private slots:
    void pins() { // the defaults, which every other test replaces
        const Options o;
        QCOMPARE(o.releaseUrl.toString(), QString("https://github.com/majd/ipatool/releases/download/v2.8.3"));
        QCOMPARE(o.redirectHost, QString("release-assets.githubusercontent.com"));
        QVERIFY(pinnedSha256("amd64").startsWith("93ba1749") && pinnedSha256("arm64").startsWith("fcc8ba26"));
        QVERIFY(pinnedSha256("riscv64").isEmpty());
    }
    void installsOnlyTheTool() {
        Server server; QTemporaryDir data;
        QCOMPARE(install(server.options(data.path())), QString());
        QCOMPARE(server.paths, QStringList({"/v/ipatool-2.8.3-linux-arm64.tar.gz", "/asset"}));
        const QString tool = data.path() + "/tools/ipatool-2.8.3/ipatool";
        QCOMPARE(toolPath(data.path()), tool);
        QFile f(tool);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("the tool"));
        const auto others = QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther;
        QVERIFY((QFileInfo(tool).permissions() & others) == others);
        QVERIFY(QFileInfo(tool).isExecutable() && !(QFileInfo(tool).permissions() & (QFile::WriteGroup | QFile::WriteOther)));
        QVERIFY(!(QFileInfo(QFileInfo(tool).path()).permissions() & others));
        QCOMPARE(below(data.path() + "/tools"), QStringList{"ipatool-2.8.3"});
        QCOMPARE(below(data.path() + "/tools/ipatool-2.8.3"), QStringList{"ipatool"});
    }
    void failuresLeaveNothing() {
        Server server; QTemporaryDir data;
        Options o = server.options(data.path());
        o.sha256 = QByteArray(64, '0');
        QVERIFY(install(o).contains("SHA-256"));
        o.sha256.clear(); // the pinned one, which this archive does not have
        QVERIFY(install(o).contains("SHA-256"));
        o = server.options(data.path());
        o.maxBytes = 10;
        QVERIFY(install(o).contains("too large"));
        server.body = release("bin/ipatool-2.8.3-linux-amd64");
        QVERIFY(install(server.options(data.path())).contains("unpacked"));
        QCOMPARE(below(data.path()), QStringList());
    }
    void redirects() {
        Server server; QTemporaryDir data;
        server.location = server.base() + "/v/again";
        QVERIFY(install(server.options(data.path())).contains("redirect"));
        QCOMPARE(server.paths.size(), 2);
        // Another host, and no https. ".invalid" never resolves, should a check be lost.
        Options o = server.options(data.path());
        for (const char *to : {"https://example.invalid/a", "http://example.invalid/a"}) {
            server.location = to;
            o.redirectHost = QByteArray(to).startsWith("https") ? "release-assets.githubusercontent.com" : "example.invalid";
            QVERIFY2(install(o).contains("redirect that is refused"), to);
        }
        o.releaseUrl = QUrl("http://example.invalid/v");
        QVERIFY(install(o).contains("HTTPS"));
        QCOMPARE(below(data.path()), QStringList());
    }
};

QTEST_GUILESS_MAIN(IpaToolInstallTest)
#include "ipatoolinstall_test.moc"
