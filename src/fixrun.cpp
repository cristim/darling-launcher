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
#include <QUuid>

namespace {
// The user's own git configuration applies (proxy, CA): these repositories are the launcher's, not the agent's.
bool git(const QStringList &args, const std::function<bool()> &cancelled, QString *error, QByteArray *out = nullptr) {
    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("GIT_TERMINAL_PROMPT", "0");
    process.setProcessEnvironment(env);
    process.start("git", QStringList{"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"} + args);
    // Polled, so that a cancel stops a long clone. Half an hour at most.
    for (int waited = 0; !process.waitForFinished(200) && process.state() != QProcess::NotRunning; ++waited)
        if ((cancelled && cancelled()) || waited > 5 * 60 * 30) { process.kill(); process.waitForFinished(5000); break; }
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

FixRun::Source FixRun::prepare(const QString &repo, const QByteArray &report, const std::function<bool()> &cancelled, const QString &url) {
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
        if (!QFileInfo::exists(source.cleanClone)) {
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
