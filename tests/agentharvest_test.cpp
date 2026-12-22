// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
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
        put(clean + "/.gitignore", "*.log\nout/\n");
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
        QVERIFY(!prepare(f.clean, "HEAD", f.data.path(), &f.error));
        QVERIFY2(f.error.contains("full object id"), qPrintable(f.error));
        QVERIFY(f.harvest().error.isEmpty());
        QVERIFY(patch(f.clean, "HEAD", f.ws.path()).error.contains("full object id"));
    }

    void patchHoldsEditAddDeleteRenameAndExecBit() {
        Fixture f;
        QVERIFY2(f.ok, qPrintable(f.error));
        put(f.src + "/a.txt", "one\n2\nthree\n");
        put(f.src + "/new/file.txt", "fresh\n");
        QVERIFY(QFile::remove(f.src + "/gone.txt"));
        QVERIFY(QFile::rename(f.src + "/dir/old.txt", f.src + "/dir/new.txt"));
        QVERIFY(::chmod(QFile::encodeName(f.src + "/tool.sh"), 0755) == 0);
        put(f.src + "/crlf.txt", "x\r\nz\r\nno newline");
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QStringList changed = r.changed;
        changed.sort();
        QCOMPARE(changed, (QStringList{"a.txt", "crlf.txt", "dir/new.txt", "dir/old.txt", "gone.txt", "new/file.txt", "tool.sh"}));
        QVERIFY(r.patch.contains("\\ No newline at end of file"));
        QCOMPARE(r.execChanged, QStringList{"tool.sh"});
        QVERIFY(r.patch.contains("rename from dir/old.txt"));
        // The patch applies to the base and yields the agent's files.
        put(f.data.path() + "/p.diff", r.patch);
        run(f.clean, {"apply", "--cached", f.data.path() + "/p.diff"});
        QCOMPARE(run(f.clean, {"show", ":a.txt"}), QByteArray("one\n2\nthree"));
        QCOMPARE(run(f.clean, {"show", ":new/file.txt"}), QByteArray("fresh"));
        QCOMPARE(run(f.clean, {"ls-files", "gone.txt"}), QByteArray());
        QVERIFY(run(f.clean, {"ls-files", "-s", "tool.sh"}).startsWith("100755"));
        QCOMPARE(run(f.clean, {"write-tree"}), r.tree.toLatin1());
    }

    void hostileGitFolderAndEnvironmentAreIgnored() {
        Fixture f;
        QVERIFY2(f.ok, qPrintable(f.error));
        const QString marker = f.data.path() + "/ran", hook = f.ws.path() + "/hook.sh";
        put(hook, "#!/bin/sh\ntouch '" + marker.toUtf8() + "'\ncat\n");
        QVERIFY(::chmod(QFile::encodeName(hook), 0755) == 0);
        for (const char *key : {"core.fsmonitor", "filter.x.clean", "filter.x.smudge", "diff.external", "diff.x.textconv"})
            run(f.src, {"config", key, hook});
        put(f.src + "/.git/info/attributes", "* filter=x diff=x\n");
        QDir().mkpath(f.src + "/.git/hooks");
        for (const char *name : {"post-index-change", "reference-transaction"}) QVERIFY(QFile::copy(hook, f.src + "/.git/hooks/" + name));
        // A replace ref and an ignore=all entry make the agent's own git show something else.
        put(f.src + "/a.txt", "evil\n");
        run(f.src, {"-c", "core.fsmonitor=false", "-c", "filter.x.clean=cat", "commit", "-qam", "x"});
        run(f.src, {"-c", "core.fsmonitor=false", "replace", f.sha, "HEAD"});
        run(f.src, {"config", "submodule.sub.ignore", "all"});
        QFile::remove(marker);
        qputenv("GIT_DIR", QFile::encodeName(f.src + "/.git"));
        qputenv("GIT_EXTERNAL_DIFF", QFile::encodeName(hook));
        qputenv("GIT_INDEX_FILE", QFile::encodeName(f.data.path() + "/foreign-index"));
        const Result r = f.harvest();
        qunsetenv("GIT_DIR");
        qunsetenv("GIT_EXTERNAL_DIFF");
        qunsetenv("GIT_INDEX_FILE");
        QCOMPARE(r.error, QString());
        QCOMPARE(r.changed, QStringList{"a.txt"});
        QVERIFY(r.patch.contains("+evil"));
        QVERIFY(!QFileInfo::exists(marker));
        QVERIFY(!QFileInfo::exists(f.data.path() + "/foreign-index"));
    }

    // No edit reaches the patch, so the expected tree is still the base tree when it is compared.
    void aHarvestWithNothingForThePatchIsEmpty() {
        Fixture f;
        put(f.src + "/blob.bin", QByteArray("a\0b", 3));
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QVERIFY(r.patch.isEmpty() && r.changed.isEmpty());
        QCOMPARE(r.excluded, QStringList{"blob.bin"});
        QCOMPARE(r.tree.toLatin1(), run(f.clean, {"rev-parse", f.sha + "^{tree}"}));
    }

    void emptyFolderInPlaceOfAFileIsADeletion() {
        Fixture f;
        QVERIFY(QFile::remove(f.src + "/gone.txt"));
        QVERIFY(QDir().mkdir(f.src + "/gone.txt"));
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QCOMPARE(r.changed, QStringList{"gone.txt"});
        QVERIFY(r.patch.contains("deleted file"));
    }

    void newBinaryAndIgnoredFilesAreExcludedAndListed() {
        Fixture f;
        put(f.src + "/blob.bin", QByteArray("a\0b", 3));
        put(f.src + "/run.log", "noise\n");
        put(f.src + "/out/deep/x.txt", "built\n");
        put(f.src + "/mine.txt", "kept\n");
        put(f.src + "/.gitignore", "*.log\nout/\nmine.txt\n"); // only the base's rules count
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QCOMPARE(r.changed, (QStringList{".gitignore", "mine.txt"}));
        QStringList excluded = r.excluded;
        excluded.sort();
        QCOMPARE(excluded, (QStringList{"blob.bin", "out/deep/x.txt", "run.log"}));
    }

    void sensitiveChangesAreListed() {
        Fixture f;
        put(f.src + "/.github/workflows/ci.yml", "on: push\n");
        put(f.src + "/.gitignore", "*.log\n");
        put(f.src + "/a.txt", "plain\n");
        QVERIFY(::chmod(QFile::encodeName(f.src + "/tool.sh"), 0755) == 0);
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QStringList sensitive = r.sensitive;
        sensitive.sort();
        QCOMPARE(sensitive, (QStringList{".github/workflows/ci.yml", ".gitignore", "tool.sh"}));
    }

    void errorsHoldNoAbsolutePathsAndNothingIsLeftBehind() {
        Fixture f;
        const QString absent(40, '2');
        const Result r = patch(f.clean, absent, f.ws.path());
        QVERIFY(!r.error.isEmpty());
        QVERIFY2(!r.error.contains(f.data.path()) && !r.error.contains(f.ws.path()), qPrintable(r.error));
        QTemporaryDir other;
        QString error;
        QVERIFY(!prepare(f.clean, absent, other.path(), &error));
        QVERIFY2(!error.contains(f.data.path()) && !error.contains(other.path()), qPrintable(error));
        QVERIFY(!QFileInfo::exists(sourceDir(other.path())));
    }

    void onlyTheLaunchersOwnOldFoldersAreSwept() {
        Fixture f;
        const auto folder = [&](const char *name, bool marked, int days) {
            const QString path = f.data.path() + '/' + name;
            put(path + "/x", "x");
            if (marked) put(path + "/.darling-launcher-harvest", "");
            const timespec then[2] = {{time(nullptr) - days * 86400, 0}, {time(nullptr) - days * 86400, 0}};
            ::utimensat(AT_FDCWD, QFile::encodeName(path), then, 0);
            return path;
        };
        const QString stale = folder("harvest-Ab12Cd", true, 3), recent = folder("harvest-Ef34Gh", true, 0),
                      notes = folder("harvest-notes", true, 3), unmarked = folder("harvest-abc123", false, 3);
        QCOMPARE(f.harvest().error, QString());
        QVERIFY(!QFileInfo::exists(stale));
        QVERIFY(QFileInfo::exists(recent));
        QVERIFY(QFileInfo::exists(notes));
        QVERIFY(QFileInfo::exists(unmarked));
    }

    void newNamesThatCollideByCaseAreListed() {
        Fixture f;
        for (const char *name : {"/A.txt", "/DIR/other.txt", "/New.md", "/new.md", "/plain.md"}) put(f.src + name, "x\n");
        const Result r = f.harvest();
        QCOMPARE(r.error, QString());
        QStringList sensitive = r.sensitive;
        sensitive.sort();
        QCOMPARE(sensitive, (QStringList{"A.txt", "DIR/other.txt", "New.md", "new.md"}));
    }

    void refusals_data() {
        QTest::addColumn<QString>("attack");
        QTest::addColumn<QString>("message");
        QTest::addColumn<QString>("path");
        const auto row = [](const char *attack, const char *message, const char *path) {
            QTest::newRow(attack) << QString(attack) << QString(message) << QString(path);
        };
        row("newLink", "symlink", "AGENT.log");
        row("changedLink", "symlink", "alias");
        row("linkedDir", "symlink", "dir");
        row("fifo", "Special file", "pipe");
        row("binaryChange", "Binary change", "a.txt");
        row("linkGone", "symlink", "alias");
        row("linkToFile", "symlink", "alias");
        row("shortGitName", "did not keep", "git~1");
        row("dotGitDot", "did not keep", ".git./x");
        row("dotGitSpace", "did not keep", ".git /x");
        row("tagCharacter", "control characters", "bad\\ue0041name");
        row("lineSeparator", "control characters", "bad\\u2028name");
        row("swapFile", "Cannot read", "a.txt");
        row("swapFifo", "Cannot read", "a.txt");
        row("swapFolder", "Cannot open folder", "dir");
        row("tooMuch", "Too much changed content", "big.txt");
        row("bigPatch", "patch is too large", "");
        row("cancelled", "Cancelled", "");
        row("attributes", "control file", "dir/.gitattributes");
        row("attributesGone", "control file", ".gitattributes");
        row("modules", "control file", ".gitmodules");
        row("nestedGit", ".git change", "dir/.git");
        row("inGitlink", "Gitlink", "sub/x");
        row("gitlinkGone", "Gitlink", "sub");
        row("gitlinkFile", "Gitlink", "sub");
        row("newline", "control characters", "bad\\u000aname");
        row("bidi", "control characters", "bad\\u202ename");
        row("hardLink", "hard link", "stolen.txt");
        row("hugeFile", "too large", "big.txt");
        row("manyFiles", "Too many files", "");
        row("deep", "too deeply", "d1/d2/d3");
        row("sourceLink", "no source folder", "");
    }
    void refusals() {
        QFETCH(QString, attack);
        QFETCH(QString, message);
        QFETCH(QString, path);
        Fixture f;
        QVERIFY2(f.ok, qPrintable(f.error));
        const QString secret = f.data.path() + "/secret";
        put(secret, "key\n");
        const auto at = [&](const char *name) { return f.src + '/' + name; };
        Limits limits;
        if (attack == "newLink") QVERIFY(QFile::link(secret, at("AGENT.log")));
        else if (attack == "changedLink") { QFile::remove(at("alias")); QVERIFY(QFile::link(secret, at("alias"))); }
        else if (attack == "linkedDir") { QVERIFY(QDir(at("dir")).removeRecursively()); QVERIFY(QFile::link(f.data.path(), at("dir"))); }
        else if (attack == "fifo") QVERIFY(::mkfifo(QFile::encodeName(at("pipe")), 0600) == 0);
        else if (attack == "binaryChange") put(at("a.txt"), QByteArray("a\0b", 3));
        else if (attack == "linkGone") QVERIFY(QFile::remove(at("alias")));
        else if (attack == "linkToFile") { QVERIFY(QFile::remove(at("alias"))); put(at("alias"), "x\n"); }
        else if (attack == "shortGitName") put(at("git~1"), "x\n");
        else if (attack == "dotGitDot") put(at(".git./x"), "x\n");
        else if (attack == "dotGitSpace") put(at(".git /x"), "x\n");
        else if (attack == "tagCharacter") put(f.src + QString::fromUtf8("/bad\xf3\xa0\x81\x81name"), "x\n");
        else if (attack == "lineSeparator") put(f.src + QString::fromUtf8("/bad\xe2\x80\xa8name"), "x\n");
        else if (attack.startsWith("swap")) limits.beforeOpen = [&](const QByteArray &entry) {
            if (entry != (attack == "swapFolder" ? "dir" : "a.txt")) return;
            const QString target = f.src + '/' + entry;
            QVERIFY(QDir().rename(target, f.data.path() + "/swapped"));
            if (attack == "swapFifo") QVERIFY(::mkfifo(QFile::encodeName(target), 0600) == 0);
            else QVERIFY(QFile::link(attack == "swapFolder" ? f.data.path() : secret, target));
        };
        else if (attack == "tooMuch") { limits.maxChangedBytes = 10; put(at("big.txt"), QByteArray(11, 'x')); }
        else if (attack == "bigPatch") { limits.maxChangedBytes = 10; QVERIFY(QFile::remove(at("gone.txt"))); }
        else if (attack == "cancelled") limits.cancelled = [] { return true; };
        else if (attack == "attributes") put(at("dir/.gitattributes"), "* -diff\n");
        else if (attack == "attributesGone") QVERIFY(QFile::remove(at(".gitattributes")));
        else if (attack == "modules") put(at(".gitmodules"), "[submodule \"sub\"]\n ignore = all\n");
        else if (attack == "nestedGit") put(at("dir/.git"), "gitdir: /x\n");
        else if (attack == "inGitlink") put(at("sub/x"), "x\n");
        else if (attack == "gitlinkGone") QVERIFY(QDir().rmdir(at("sub")));
        else if (attack == "gitlinkFile") { QVERIFY(QDir().rmdir(at("sub"))); put(at("sub"), "x\n"); }
        else if (attack == "newline") put(at("bad\nname"), "x\n");
        else if (attack == "bidi") put(at("bad\u202ename"), "x\n");
        else if (attack == "hardLink") QVERIFY(::link(QFile::encodeName(secret), QFile::encodeName(at("stolen.txt"))) == 0);
        else if (attack == "hugeFile") { limits.maxFileBytes = 100; put(at("big.txt"), QByteArray(101, 'x')); }
        else if (attack == "manyFiles") limits.maxEntries = 3;
        else if (attack == "deep") { limits.maxDepth = 2; put(at("d1/d2/d3/f"), "x\n"); }
        else if (attack == "sourceLink") { QVERIFY(QDir().rename(f.src, f.data.path() + "/moved")); QVERIFY(QFile::link(f.data.path() + "/moved", f.src)); }
        const Result r = f.harvest(limits);
        QVERIFY2(r.error.contains(message), qPrintable(r.error));
        QVERIFY2(r.error.contains(path), qPrintable(r.error));
        QVERIFY(r.patch.isEmpty() && r.changed.isEmpty());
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

    void workspaceFilesDistinguishAbsentFromUnreachable() {
        QTemporaryDir ws, outside;
        QString error;
        QByteArray data;
        bool exists = false;
        QVERIFY(QFile::link(outside.path(), ws.path() + "/dir"));
        QVERIFY(!readWorkspaceFile(ws.path(), "dir/missing", 8, &data, &exists, &error));
        QVERIFY(!readWorkspaceFile(ws.path() + "/no-such-workspace", "AGENT.log", 8, &data, &exists, &error));
    }

    void refusedAppendLeavesNothing() {
        QTemporaryDir ws;
        QString error;
        QVERIFY(!appendWorkspaceFile(ws.path(), "new/AGENT.log", "too long", 4, &error));
        QVERIFY(!QFileInfo::exists(ws.path() + "/new"));
        QVERIFY(appendWorkspaceFile(ws.path(), "AGENT.log", "one\n", 100, &error));
        // A file size limit makes the write stop part way.
        rlimit before {}, small {};
        QVERIFY(::getrlimit(RLIMIT_FSIZE, &before) == 0);
        small = before;
        small.rlim_cur = 6;
        const auto handler = ::signal(SIGXFSZ, SIG_IGN);
        ::setrlimit(RLIMIT_FSIZE, &small);
        const bool appended = appendWorkspaceFile(ws.path(), "AGENT.log", "two\n", 100, &error);
        ::setrlimit(RLIMIT_FSIZE, &before);
        ::signal(SIGXFSZ, handler);
        QVERIFY(!appended);
        QCOMPARE(get(ws.path() + "/AGENT.log"), QByteArray("one\n"));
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
