// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "fixrun.h"
#include <QDir>
#include <QLockFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <csignal>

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
        QVERIFY(script("gh", "echo 1073741824")); // KB, as GitHub reports it: 1 TB
        const QString full = FixRun::prepare("darlinghq/huge", "{}", {}).error;
        QVERIFY2(full.contains("about 1024.0 GB"), qPrintable(full));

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
