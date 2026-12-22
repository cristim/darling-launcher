// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <sys/stat.h>
#include <unistd.h>

using namespace AgentHarvest;

namespace {
void put(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}
QByteArray get(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
}
}

class AgentHarvestTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
private slots:
    void initTestCase() { qputenv("HOME", QFile::encodeName(home.path())); }

    void workspaceFilesRefuseLinks() {
        QTemporaryDir ws, outside;
        const QString victim = outside.path() + "/bashrc";
        put(victim, "keep\n");
        QVERIFY(QFile::link(victim, ws.path() + "/AGENT.log"));
        QVERIFY(::link(QFile::encodeName(victim), QFile::encodeName(ws.path() + "/proposal.json")) == 0);
        QString error;
        QByteArray data;
        bool exists = false;
        for (const QString name : {"AGENT.log", "proposal.json"}) {
            QVERIFY(!appendWorkspaceFile(ws.path(), name, "evil\n", 100, &error));
            QVERIFY2(error.contains(name), qPrintable(error));
            QVERIFY(!readWorkspaceFile(ws.path(), name, 100, &data, &exists, &error));
            QVERIFY(data.isEmpty());
        }
        QCOMPARE(get(victim), QByteArray("keep\n"));
        QVERIFY(QFile::link(outside.path(), ws.path() + "/dir"));
        QVERIFY(!readWorkspaceFile(ws.path(), "dir/bashrc", 100, &data, &exists, &error));
    }

    void workspaceFilesAppendAndCap() {
        QTemporaryDir ws;
        QString error;
        QByteArray data;
        bool exists = true;
        QVERIFY(readWorkspaceFile(ws.path(), "AGENT.log", 8, &data, &exists, &error));
        QVERIFY(!exists);
        QVERIFY(appendWorkspaceFile(ws.path(), "AGENT.log", "one\n", 8, &error));
        QVERIFY(appendWorkspaceFile(ws.path(), "AGENT.log", "two\n", 8, &error));
        QVERIFY(!appendWorkspaceFile(ws.path(), "AGENT.log", "x", 8, &error));
        QVERIFY(readWorkspaceFile(ws.path(), "AGENT.log", 8, &data, &exists, &error));
        QCOMPARE(data, QByteArray("one\ntwo\n"));
        QVERIFY(!readWorkspaceFile(ws.path(), "AGENT.log", 7, &data, &exists, &error));
        QVERIFY(::mkfifo(QFile::encodeName(ws.path() + "/fifo"), 0600) == 0);
        QVERIFY(!readWorkspaceFile(ws.path(), "fifo", 8, &data, &exists, &error));
    }
};

QTEST_GUILESS_MAIN(AgentHarvestTest)
#include "agentharvest_test.moc"
