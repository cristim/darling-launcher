// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "fixrun.h"
#include <QDir>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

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
