// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixrun.h"
#include "agentharvest.h"
#include "discovery.h"
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUuid>
#include <csignal>
#include <unistd.h>

namespace {
// The user's own git configuration applies (proxy, CA): these repositories are the launcher's, not the agent's.
// Polled, so that a cancel stops a long clone or lookup. Its own process group: a clone's transport helper is
// a child of git and would go on downloading.
void runPolled(QProcess &process, const QString &program, const QStringList &args, const std::function<bool()> &cancelled, int seconds) {
    process.setChildProcessModifier([] { ::setpgid(0, 0); });
    process.start(program, args);
    for (int waited = 0; !process.waitForFinished(200) && process.state() != QProcess::NotRunning; ++waited)
        if ((cancelled && cancelled()) || waited > 5 * seconds) { ::kill(-pid_t(process.processId()), SIGKILL); process.waitForFinished(5000); break; }
}
bool git(const QStringList &args, const std::function<bool()> &cancelled, QString *error, QByteArray *out = nullptr) {
    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("GIT_TERMINAL_PROMPT", "0");
    process.setProcessEnvironment(env);
    runPolled(process, "git", QStringList{"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"} + args, cancelled, 30 * 60);
    if (cancelled && cancelled()) { *error = "Cancelled."; return false; }
    if (process.error() == QProcess::FailedToStart || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        *error = "git failed: " + QString::fromUtf8(process.readAllStandardError()).trimmed().right(300);
        return false;
    }
    if (out) *out = process.readAllStandardOutput().trimmed();
    return true;
}
// A folder only this user can enter.
bool privateDir(const QString &path) {
    return QDir().mkpath(path) && !QFileInfo(path).isSymLink()
        && QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}
// What GitHub says the repository takes, in bytes; 0 when it cannot say.
qint64 repositoryBytes(const QString &repo, const std::function<bool()> &cancelled) {
    QProcess process;
    runPolled(process, QStandardPaths::findExecutable("gh"), {"api", "repos/" + repo, "--jq", ".size"}, cancelled, 30);
    if (process.error() == QProcess::FailedToStart || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) return 0;
    return process.readAllStandardOutput().trimmed().toLongLong() * 1024;
}
}

QString FixRun::spaceProblem(const QString &folder, qint64 repoBytes) {
    constexpr qint64 Spare = 3LL << 30;
    const qint64 free = QStorageInfo(folder).bytesAvailable();
    if (free >= 0 && free - Spare >= repoBytes) return {};
    const auto gb = [](qint64 bytes) { return QString::number(double(bytes) / (1 << 30), 'f', 1) + " GB"; };
    return "Not enough free space for the source: " + (repoBytes > 0 ? "the repository takes about " + gb(repoBytes) + " and " : QString())
        + "3 GB must stay spare, but " + (free < 0 ? QString("the free space cannot be read") : "only " + gb(free) + " is free") + " in " + folder + ".";
}

QString FixRun::proposedRepo(const QString &library) {
    const QString name = QFileInfo(library).fileName();
    for (const auto &[file, repo] : {std::pair{"Foundation", "darling-foundation"}, std::pair{"CoreFoundation", "darling-corefoundation"},
                                     std::pair{"AppKit", "darling-cocotron"}, std::pair{"Security", "darling-security"},
                                     std::pair{"libobjc.A.dylib", "darling-objc4"}})
        if (name == file) return QString("darlinghq/") + repo;
    return "darlinghq/darling";
}

bool FixRun::validRepo(const QString &repo) {
    static const QRegularExpression valid("\\Adarlinghq/[A-Za-z0-9_][A-Za-z0-9_.-]*\\z");
    return valid.match(repo).hasMatch();
}

FixRun::Source FixRun::prepare(const QString &repo, const QByteArray &report, const std::function<bool()> &cancelled, const QString &url, const QString &base) {
    Source source;
    const auto failed = [](const QString &why) { Source s; s.error = why; return s; };
    if (!validRepo(repo)) return failed("Choose a darlinghq repository.");
    const QString data = LauncherDiscovery::dataRoot(), clones = data + "/clean", folders = data + "/source-fixes";
    if (!privateDir(clones) || !privateDir(folders)) return failed("Cannot create the launcher's source folders.");
    source.cleanClone = clones + '/' + repo.section('/', 1);
    {
        QLockFile lock(source.cleanClone + ".lock");
        lock.setStaleLockTime(0);
        if (!lock.tryLock(0)) return failed("Another fix is updating the source of " + repo + ". Try again when its agent has started.");
        const bool cloned = QFileInfo::exists(source.cleanClone);
        // An existing clone still needs room to fetch into and for the workspace. The tests' own small
        // sources do not: their result must not depend on the free space of the machine.
        if (url.isEmpty()) {
            const qint64 bytes = cloned ? 0 : repositoryBytes(repo, cancelled);
            if (const QString full = spaceProblem(clones, bytes); !full.isEmpty()) return failed(full);
        }
        if (!cloned) {
            // Cloned under another name, so that an interrupted clone is never taken for a complete one.
            const QString partial = source.cleanClone + ".partial";
            QDir(partial).removeRecursively();
            if (!git({"clone", "-q", "--no-checkout", url.isEmpty() ? "https://github.com/" + repo + ".git" : url, partial}, cancelled, &source.error)
                || !QDir().rename(partial, source.cleanClone)) {
                QDir(partial).removeRecursively();
                return failed("Cannot clone " + repo + ". " + source.error);
            }
        } else if (!git({"-C", source.cleanClone, "fetch", "-q", "--prune", "origin"}, cancelled, &source.error)) {
            return failed("Cannot update the source of " + repo + ". " + source.error);
        }
        QByteArray sha;
        if (!git({"-C", source.cleanClone, "rev-parse", "--verify", "refs/remotes/origin/HEAD"}, cancelled, &source.error, &sha))
            return failed("Cannot find the default branch of " + repo + ". " + source.error);
        source.base = QString::fromLatin1(sha);
        if (!base.isEmpty()) {
            if (!git({"-C", source.cleanClone, "merge-base", "--is-ancestor", base, source.base}, cancelled, &source.error))
                return failed("The commit the nightly was built from, " + base + ", is not in the history of the default branch of " + repo
                              + ". No agent was started. " + source.error);
            source.base = base;
        }
    }
    source.workspace = folders + "/fix-" + QUuid::createUuid().toString(QUuid::Id128).left(12);
    if (!QDir().mkdir(source.workspace) || !privateDir(source.workspace)) return failed("Cannot create the fix workspace.");
    QSaveFile file(source.workspace + "/TROUBLESHOOTING.json");
    if (!file.open(QIODevice::WriteOnly) || file.write(report) != report.size() || !file.commit()) return failed("Cannot save the diagnostic report.");
    QString error;
    if (!AgentHarvest::prepare(source.cleanClone, source.base, source.workspace, &error)) return failed(error);
    return source;
}

QString FixRun::savePatch(const QString &workspace, const QByteArray &patch, QString *error) {
    const QString folder = LauncherDiscovery::dataRoot() + "/fixes", path = folder + '/' + QFileInfo(workspace).fileName() + ".patch";
    QSaveFile file(path);
    if (privateDir(folder) && file.open(QIODevice::WriteOnly) && file.write(patch) == patch.size() && file.commit()) return path;
    *error = "Cannot save the patch to " + path;
    return {};
}
