// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "componenttree.h"
#include "fixrun.h"
#include "nightlyruntime.h"
#include <QDir>
#include <QLockFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>
#include <unistd.h>

namespace {
QByteArray git(const QString &dir, const QStringList &args) {
    QProcess p;
    p.setWorkingDirectory(dir);
    p.start("git", QStringList{"-c", "user.name=t", "-c", "user.email=t@example.invalid"} + args);
    if (!p.waitForFinished() || p.exitCode() != 0) qWarning() << args << p.readAllStandardError();
    return p.readAllStandardOutput().trimmed();
}
bool commit(const QString &dir, const QString &name) {
    QFile f(dir + '/' + name);
    if (!f.open(QIODevice::WriteOnly) || f.write("text\n") < 0) return false;
    f.close();
    git(dir, {"add", "."});
    git(dir, {"commit", "-qm", name});
    return true;
}
}

class FixRunTest : public QObject {
    Q_OBJECT
    QTemporaryDir home;
private slots:
    void initTestCase() { qputenv("HOME", QFile::encodeName(home.path())); }

    void proposesADarlinghqRepository() {
        QCOMPARE(FixRun::proposedRepo("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"), QString("darlinghq/darling-foundation"));
        QCOMPARE(FixRun::proposedRepo("/usr/lib/libunknown.dylib"), QString("darlinghq/darling"));
        for (const char *bad : {"other/darling", "darlinghq/../x", "darlinghq/", "darlinghq/a b", "https://github.com/darlinghq/darling"})
            QVERIFY2(!FixRun::validRepo(bad), bad);
    }

    void preparesAWorkspaceOutsideTheCleanClone() {
        QTemporaryDir upstream;
        git(upstream.path(), {"init", "-q"});
        QVERIFY(commit(upstream.path(), "a.txt"));

        const auto first = FixRun::prepare("darlinghq/fixture", "{}", {}, upstream.path());
        QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
        const QString data = home.path() + "/.darling-launcher";
        QCOMPARE(first.cleanClone, data + "/clean/fixture");
        QVERIFY(first.workspace.startsWith(data + "/source-fixes/fix-"));
        QCOMPARE(first.base.toLatin1(), git(upstream.path(), {"rev-parse", "HEAD"}));
        QVERIFY(QFileInfo::exists(first.workspace + "/TROUBLESHOOTING.json"));
        QVERIFY(QFileInfo::exists(AgentHarvest::sourceDir(first.workspace) + "/a.txt"));

        // A second run fetches what is new upstream and gets its own folder.
        QVERIFY(commit(upstream.path(), "b.txt"));
        const auto second = FixRun::prepare("darlinghq/fixture", "{}", {}, upstream.path());
        QVERIFY2(second.error.isEmpty(), qPrintable(second.error));
        QVERIFY(second.workspace != first.workspace);
        QCOMPARE(second.base.toLatin1(), git(upstream.path(), {"rev-parse", "HEAD"}));
    }

    void aPinnedCommitIsCheckedOutOrNothingIs() {
        QTemporaryDir upstream;
        git(upstream.path(), {"init", "-q"});
        QVERIFY(commit(upstream.path(), "a.txt"));
        const QString pinned = git(upstream.path(), {"rev-parse", "HEAD"});
        QVERIFY(commit(upstream.path(), "b.txt"));
        git(upstream.path(), {"checkout", "-q", "-b", "side"});
        QVERIFY(commit(upstream.path(), "c.txt"));
        const QString side = git(upstream.path(), {"rev-parse", "HEAD"});
        git(upstream.path(), {"checkout", "-q", "-"});

        const auto source = FixRun::prepare("darlinghq/pinned", "{}", {}, upstream.path(), pinned);
        QVERIFY2(source.error.isEmpty(), qPrintable(source.error));
        QCOMPARE(source.base, pinned);
        const QString tree = AgentHarvest::sourceDir(source.workspace);
        QVERIFY(QFileInfo::exists(tree + "/a.txt") && !QFileInfo::exists(tree + "/b.txt"));

        // One on another branch, one the clone never had, and a name that moves.
        for (const QString &bad : {side, QString(40, '0'), QString("HEAD")}) {
            const auto refused = FixRun::prepare("darlinghq/pinned", "{}", {}, upstream.path(), bad);
            QVERIFY2(!refused.error.isEmpty() && refused.workspace.isEmpty(), qPrintable(bad));
        }
    }

    void takesTheBaseOnlyFromAUsableTree() {
        const QString data = home.path() + "/.darling-launcher", id = "nightly-20261220-0123456789";
        const QString nightly = data + "/runtimes/" + id, tree = data + "/component-trees/" + id, json = tree + "/component-tree.json";
        const QString commit = "0123456789" + QString(30, 'a'), sha(40, 'b');
        const QString launcher = NightlyRuntime::launcherPath(nightly);
        const auto put = [](const QString &path, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile::remove(path);
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto text = [&](const QString &top, const QString &path, const QString &pin) {
            return QString(R"({"commit":"%1","repos":{"darlinghq/foo":{"path":"%2","sha":"%3"}}})").arg(top, path, pin).toUtf8();
        };
        const auto why = [&](const QString &repo = "darlinghq/foo") {
            QString reason;
            const QString base = ComponentTree::read(launcher).base(repo, &reason);
            return base.isEmpty() ? reason : base;
        };
        QVERIFY2(why().contains("is not installed"), qPrintable(why()));
        QString reason;
        QVERIFY(ComponentTree::read("/usr/bin/darling").base("darlinghq/foo", &reason).isEmpty() && reason.contains("nightly"));
        QVERIFY(QDir().mkpath(nightly + "/opt/darling/libexec/darling/private/etc") && QDir().mkpath(tree + "/source/src/foo") && QDir().mkpath(tree + "/build"));
        for (const QString &program : {launcher, nightly + "/opt/darling/bin/darlingserver"})
            QVERIFY(put(program, "userns_allowed") && QFile::setPermissions(program, QFile::ReadOwner | QFile::ExeOwner));
        QVERIFY2(why().contains("receipt"), qPrintable(why()));
        QVERIFY(put(nightly + "/nightly-receipt.json", R"({"commit":"0123456789"})"));
        QVERIFY2(why().contains("no component tree"), qPrintable(why()));

        QVERIFY(put(json, text(commit, "source/src/foo", sha)));
        QCOMPARE(why(), sha);
        QCOMPARE(why("darlinghq/darling"), commit); // the superproject is at the tree's own commit
        QVERIFY2(why("darlinghq/bar").contains("does not hold"), qPrintable(why("darlinghq/bar")));
        QVERIFY(put(json, text(commit, ".", sha)));
        QCOMPARE(why(), sha);

        QVERIFY(put(json, text(QString(40, 'c'), "source/src/foo", sha)));
        QVERIFY2(why().contains("the nightly from"), qPrintable(why()));
        QVERIFY(QFile::link(tree + "/source/src", tree + "/linked"));
        QVERIFY(QDir().mkpath(tree + "/../outside"));
        const QList<QByteArray> bad = {
            "not json", text(commit.left(39), "source/src/foo", sha), text(commit, "source/src/foo", "main"), text(commit, "source/src/foo", sha.toUpper()),
            text(commit, "../outside", sha), text(commit, tree + "/source/src/foo", sha), text(commit, "linked/foo", sha), text(commit, "src/absent", sha),
            text(commit, "source/src/foo", sha).replace("darlinghq/foo", "foo"), text(commit, "source/src/foo", sha).replace("darlinghq/foo", "darlinghq/darling"),
            text(commit, "source/src/foo", sha) + QByteArray(1 << 20, ' '), "{\"commit\":\"" + commit.toUtf8() + "\",\"repos\":[]}"};
        for (const QByteArray &bytes : bad) {
            QVERIFY(put(json, bytes));
            QVERIFY2(why().contains("not usable"), bytes.left(200).constData());
        }
        // A link in place of a folder that is built from would lead the build elsewhere.
        QVERIFY(put(json, text(commit, ".", sha)));
        for (const char *part : {"source", "build"}) {
            QVERIFY(QDir(tree).rename(part, "moved") && QFile::link(tree + "/moved", tree + '/' + part));
            QVERIFY2(why().contains("not usable"), qPrintable(why()));
            QVERIFY(QFile::remove(tree + '/' + part));
            QVERIFY2(why().contains("not usable"), qPrintable(why()));
            QVERIFY(QDir(tree).rename("moved", part));
            QCOMPARE(why(), sha);
        }
        // Neither a link nor a second name of the file is followed.
        QVERIFY(put(tree + "/real.json", text(commit, "source/src/foo", sha)) && QFile::remove(json));
        QVERIFY(QFile::link(tree + "/real.json", json));
        QVERIFY2(why().contains("not usable"), qPrintable(why()));
        QVERIFY(QFile::remove(json));
        QCOMPARE(::link(QFile::encodeName(tree + "/real.json").constData(), QFile::encodeName(json).constData()), 0);
        QVERIFY2(why().contains("not usable"), qPrintable(why()));
    }

    void failedOrCancelledClonesLeaveNothing() {
        const QString clean = home.path() + "/.darling-launcher/clean";
        QVERIFY(!FixRun::prepare("darlinghq/absent", "{}", {}, home.path() + "/nowhere").error.isEmpty());
        QVERIFY(!FixRun::prepare("darlinghq/absent", "{}", [] { return true; }, home.path() + "/nowhere").error.isEmpty());
        QVERIFY(!QFileInfo::exists(clean + "/absent") && !QFileInfo::exists(clean + "/absent.partial"));
    }

    void cancellingACloneAlsoEndsItsHelpers() {
        QTemporaryDir bin;
        const QString pidFile = bin.path() + "/helper";
        QFile git(bin.path() + "/git");
        QVERIFY(git.open(QIODevice::WriteOnly));
        // Stands for git with its transport helper: the helper must not outlive the cancel.
        git.write("#!/bin/sh\n/usr/bin/sleep 60 &\necho $! > '" + pidFile.toUtf8() + "'\nwait\n");
        git.close();
        QVERIFY(git.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto path = qgetenv("PATH");
        const auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        qputenv("PATH", bin.path().toUtf8() + ':' + path);
        auto helper = [&] { QFile f(pidFile); return f.open(QIODevice::ReadOnly) ? pid_t(f.readAll().trimmed().toInt()) : pid_t(0); };
        QVERIFY(!FixRun::prepare("darlinghq/slow", "{}", [&] { return helper() > 0; }, "unused").error.isEmpty());
        QVERIFY(helper() > 0);
        QTRY_VERIFY(::kill(helper(), 0) != 0);
    }

    void oneUpdateOfARepositoryAtATime() {
        const QString clones = home.path() + "/.darling-launcher/clean";
        QVERIFY(QDir().mkpath(clones));
        QLockFile held(clones + "/busy.lock");
        QVERIFY(held.tryLock(0));
        QVERIFY(FixRun::prepare("darlinghq/busy", "{}", {}, "unused").error.startsWith("Another fix"));
    }

    void refusesToCloneWithoutRoom() {
        const QString problem = FixRun::spaceProblem(home.path(), 1LL << 60);
        QVERIFY2(problem.contains("about 1073741824.0 GB") && problem.contains("3 GB") && problem.contains("is free"), qPrintable(problem));
    }

    void asksGitHubForTheSizeAndCanBeCancelledMeanwhile() {
        QTemporaryDir bin;
        auto script = [&](const char *name, const QByteArray &body) {
            QFile file(bin.path() + '/' + name);
            return file.open(QIODevice::WriteOnly) && file.write("#!/bin/sh\n" + body + "\n") > 0
                && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        };
        const auto path = qgetenv("PATH");
        const auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        qputenv("PATH", bin.path().toUtf8() + ':' + path);
        // A failing git, so that nothing can reach the network whatever the space check says.
        QVERIFY(script("git", "exit 1"));
        QVERIFY(script("gh", "echo 1099511627776")); // KB, as GitHub reports it: 1 PB, more than any disk here has free
        const QString full = FixRun::prepare("darlinghq/huge", "{}", {}).error;
        QVERIFY2(full.contains("about 1048576.0 GB"), qPrintable(full));

        const QByteArray asked = (bin.path() + "/asked").toUtf8();
        QVERIFY(script("gh", "echo > '" + asked + "'; /usr/bin/sleep 60"));
        QElapsedTimer timer; timer.start();
        QVERIFY(!FixRun::prepare("darlinghq/slowgh", "{}", [&] { return QFileInfo::exists(QString::fromUtf8(asked)); }).error.isEmpty());
        QVERIFY2(timer.elapsed() < 10000, qPrintable(QString::number(timer.elapsed())));
    }

    void savesThePatchOutsideTheWorkspace() {
        QString error;
        const QString path = FixRun::savePatch(home.path() + "/.darling-launcher/source-fixes/fix-abc", "diff\n", &error);
        QCOMPARE(path, home.path() + "/.darling-launcher/fixes/fix-abc.patch");
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("diff\n"));
    }
};
QTEST_GUILESS_MAIN(FixRunTest)
#include "fixrun_test.moc"
