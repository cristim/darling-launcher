// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include <QDir>
#include <QDirIterator>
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
QByteArray run(const QString &dir, const QStringList &args) {
    QProcess p;
    p.setWorkingDirectory(dir);
    p.start("git", QStringList{"-c", "user.name=t", "-c", "user.email=t@example.invalid"} + args);
    if (!p.waitForFinished() || p.exitCode() != 0) qWarning() << args << p.readAllStandardError();
    return p.readAllStandardOutput().trimmed();
}
// A launcher-owned clean clone with one submodule entry, and a prepared workspace.
struct Fixture {
    QTemporaryDir data, ws;
    QString clean = data.path() + "/clean", sha, src = sourceDir(ws.path()), error;
    bool ok = false;
    Fixture() {
        QDir().mkpath(clean);
        run(clean, {"init", "-q"});
        put(clean + "/a.txt", "one\ntwo\nthree\n");
        put(clean + "/dir/old.txt", "alpha\nbeta\ngamma\ndelta\n");
        put(clean + "/gone.txt", "bye\n");
        put(clean + "/tool.sh", "#!/bin/sh\n");
        put(clean + "/crlf.txt", "x\r\ny\n");
        put(clean + "/.gitattributes", "*.txt text eol=crlf\n");
        QFile::link("a.txt", clean + "/alias");
        run(clean, {"add", "."});
        run(clean, {"update-index", "--add", "--cacheinfo", "160000," + QString(40, '1') + ",sub"});
        run(clean, {"commit", "-qm", "base"});
        sha = run(clean, {"rev-parse", "HEAD"});
        ok = prepare(clean, sha, ws.path(), &error);
    }
    Result harvest(const Limits &limits = {}) const { return patch(clean, sha, ws.path(), limits); }
};
}

class AgentHarvestTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
private slots:
    void initTestCase() { qputenv("HOME", QFile::encodeName(home.path())); }

    void prepareMakesAStandaloneRepository() {
        Fixture f;
        QVERIFY2(f.ok, qPrintable(f.error));
        QVERIFY(!QFileInfo::exists(f.src + "/.git/objects/info/alternates"));
        QCOMPARE(run(f.src, {"remote"}), QByteArray());
        QCOMPARE(run(f.src, {"rev-parse", "HEAD"}), f.sha.toLatin1());
        QDirIterator it(f.src + "/.git/objects", QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            struct stat st {};
            QVERIFY(::stat(QFile::encodeName(it.next()), &st) == 0);
            QCOMPARE(st.st_nlink, nlink_t(1));
        }
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QCOMPARE(r.patch, QByteArray());
        QVERIFY(!prepare(f.clean, f.sha, f.ws.path(), &f.error));
        QVERIFY(!prepare(f.clean, "--upload-pack=x", f.data.path(), &f.error));
    }

    void patchHoldsEditAddDeleteRenameAndExecBit() {
        Fixture f;
        QVERIFY2(f.ok, qPrintable(f.error));
        put(f.src + "/a.txt", "one\n2\nthree\n");
        put(f.src + "/new/file.txt", "fresh\n");
        QVERIFY(QFile::remove(f.src + "/gone.txt"));
        QVERIFY(QFile::rename(f.src + "/dir/old.txt", f.src + "/dir/new.txt"));
        QVERIFY(::chmod(QFile::encodeName(f.src + "/tool.sh"), 0755) == 0);
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QStringList changed = r.changed;
        changed.sort();
        QCOMPARE(changed, (QStringList{"a.txt", "dir/new.txt", "dir/old.txt", "gone.txt", "new/file.txt", "tool.sh"}));
        QCOMPARE(r.execChanged, QStringList{"tool.sh"});
        QVERIFY(r.patch.contains("rename from dir/old.txt"));
        // The patch applies to the base and yields the agent's files.
        put(f.data.path() + "/p.diff", r.patch);
        run(f.clean, {"apply", "--cached", f.data.path() + "/p.diff"});
        QCOMPARE(run(f.clean, {"show", ":a.txt"}), QByteArray("one\n2\nthree"));
        QCOMPARE(run(f.clean, {"show", ":new/file.txt"}), QByteArray("fresh"));
        QCOMPARE(run(f.clean, {"ls-files", "gone.txt"}), QByteArray());
        QVERIFY(run(f.clean, {"ls-files", "-s", "tool.sh"}).startsWith("100755"));
    }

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
