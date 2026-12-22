// SPDX-License-Identifier: GPL-3.0-or-later
#include "prsubmit.h"
#include "discovery.h"
#include "log.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>

namespace {
constexpr int GitTimeoutMs = 10 * 60 * 1000, GhTimeoutMs = 30 * 1000;
bool writeAll(const QString &path, const QByteArray &data) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}
QJsonObject object(const QByteArray &json) { return QJsonDocument::fromJson(json).object(); }
QString networkRoot(const QJsonObject &repo) { return (repo.contains("source") ? repo.value("source").toObject() : repo).value("full_name").toString(); }
}
QString PrSubmission::visible(const QString &text) {
    QString result;
    for (const char32_t c : text.toStdU32String()) {
        const auto category = QChar::category(c);
        if (c != '\n' && c != '\t' && (category == QChar::Other_Control || category == QChar::Other_Format || category == QChar::Separator_Line || category == QChar::Separator_Paragraph))
            result += QString("<U+%1>").arg(uint(c), 4, 16, QChar('0')).toUpper();
        else result += QString::fromUcs4(&c, 1);
    }
    return result;
}
void PrSubmission::sweep() {
    static const QRegularExpression name("^pr-[A-Za-z0-9]{6}$");
    for (const QFileInfo &entry : QDir(LauncherDiscovery::dataRoot()).entryInfoList({"pr-*"}, QDir::Dirs | QDir::NoSymLinks)) {
        const QFileInfo mark(entry.filePath() + "/owner.lock");
        if (entry.isSymLink() || !name.match(entry.fileName()).hasMatch() || mark.isSymLink() || !mark.isFile()) continue;
        QLockFile lock(mark.filePath()); lock.setStaleLockTime(0); // only a dead owner makes it stale
        if (lock.tryLock(0)) QDir(entry.filePath()).removeRecursively();
    }
}
QString PrSubmission::personalData(const QString &text) {
    static const QRegularExpression home("/(home|Users)/(?!Shared\\b)[A-Za-z0-9._-]+"),
        mail("[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.(?!png\\b|jpg\\b|tiff\\b|icns\\b|pdf\\b)[A-Za-z]{2,}"),
        token("gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|\\bsk-[A-Za-z0-9_-]{20,}|AKIA[0-9A-Z]{16}|AIza[A-Za-z0-9_-]{30,}|xox[abprs]-[A-Za-z0-9-]{10,}"
              "|eyJ[A-Za-z0-9_-]{10,}\\.eyJ[A-Za-z0-9_-]{10,}|-----BEGIN [A-Z ]*PRIVATE KEY-----");
    if (token.match(text).hasMatch()) return "a token or private key";
    if (mail.match(text).hasMatch()) return "an e-mail address";
    if (home.match(text).hasMatch() || (QDir::homePath().size() > 1 && text.contains(QDir::homePath()))) return "a home folder path";
    const QList<std::pair<QString, QString>> names{{qEnvironmentVariable("USER"), "your user name"}, {QDir::home().dirName(), "your user name"}, {QSysInfo::machineHostName(), "this computer's name"}};
    for (const auto &[name, what] : names)
        if (name.size() > 2 && name != "root" && text.contains(QRegularExpression("\\b" + QRegularExpression::escape(name) + "\\b", QRegularExpression::CaseInsensitiveOption))) return what;
    return {};
}
QString PrSubmission::review() const {
    const QString owner = request.head.section(':', 0, 0), branch = request.head.section(':', 1), fork = owner + '/' + request.repo.section('/', 1);
    auto list = [](const QString &heading, const QStringList &names) { return names.isEmpty() ? QString() : "\n" + heading + "\n  " + names.join("\n  ") + "\n"; };
    return visible("Publishing makes your git author name and e-mail address public, in the commit:\n  Name: " + userName + "\n  E-mail: " + userEmail
        + "\n\nDraft PR to " + request.repo + "\nPR base: " + baseBranch + " at " + tipSha
        + (request.base == tipSha ? QString() : "\nThe patch was made against " + request.base + ", which is not the tip of " + baseBranch + ". The commit goes on top of it.")
        + "\nHead: " + request.head + "\nTitle: " + request.title
        + "\n\nApproving pushes one new branch, " + branch + ", to " + fork + ". That may start CI runs on your fork, which count against your account's limits.\n"
        + list("Check these changes (CI, ignore rules, file modes or names differing only in case):", request.change.sensitive)
        + list("Left out of the patch (new binary or ignored files):", request.change.excluded)
        + "\nPR body:\n" + prBody + "\n\nCommit " + sha + " (tree " + treeId + "):\n\n") + shown;
}
QString PrSubmission::keep(const QString &branch) {
    if (!git({"update-ref", "refs/heads/" + branch, sha}) || !writeAll(work->filePath("change.patch"), request.change.patch)) return {};
    work->setAutoRemove(false); owner->unlock(); // without its lock file the sweep leaves the folder alone
    return work->path();
}
PrSubmission::PrSubmission(const Request &request, const QString &target, const QString &fork) : request(request), targetUrl(target), forkUrl(fork), gitProgram(QStandardPaths::findExecutable("git")), ghProgram(QStandardPaths::findExecutable("gh")) {
    if (targetUrl.isEmpty()) targetUrl = "https://github.com/" + request.repo + ".git";
    if (forkUrl.isEmpty()) forkUrl = "https://github.com/" + request.head.section(':', 0, 0) + '/' + request.repo.section('/', 1) + ".git";
}
bool PrSubmission::run(const QString &program, const QStringList &args, QByteArray *out, int timeoutMs, bool userConfig, const QByteArray &input) {
    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : env.keys())
        if (key.startsWith("GIT_") || key == "GH_HOST" || key == "GH_REPO" || key == "SSH_ASKPASS") env.remove(key);
    env.insert("GIT_TERMINAL_PROMPT", "0");
    if (!userConfig) {
        for (const char *name : {"GIT_CONFIG_GLOBAL", "GIT_CONFIG_SYSTEM"}) env.insert(name, "/dev/null");
        for (const char *name : {"GIT_CONFIG_NOSYSTEM", "GIT_ATTR_NOSYSTEM", "GIT_NO_REPLACE_OBJECTS"}) env.insert(name, "1");
    }
    process.setProcessEnvironment(env);
    process.setWorkingDirectory(work->path());
    process.start(program, args);
    process.write(input);
    process.closeWriteChannel();
    if (!process.waitForFinished(timeoutMs)) { processError = process.errorString(); process.kill(); process.waitForFinished(5000); return false; }
    if (out) *out = process.readAllStandardOutput();
    processError = QString::fromUtf8(process.readAllStandardError()).trimmed();
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}
bool PrSubmission::git(const QStringList &args, QByteArray *out, const QByteArray &input) {
    QStringList all{"-C", work->filePath("repo")};
    for (const QString &setting : {QString("core.hooksPath=/dev/null"), QString("core.fsmonitor=false"), QString("core.useReplaceRefs=false"), QString("core.attributesFile=/dev/null"),
                                   QString("credential.helper="), "credential.helper=!'" + ghProgram + "' auth git-credential", "user.name=" + userName, "user.email=" + userEmail})
        all << "-c" << setting;
    return run(gitProgram, all + args, out, GitTimeoutMs, false, input);
}
bool PrSubmission::gh(const QStringList &args, QByteArray *out) { return run(ghProgram, args, out, GhTimeoutMs); }
bool PrSubmission::prepare() {
    static const QRegularExpression repo("^darlinghq/[A-Za-z0-9_][A-Za-z0-9_.-]*$"), head("^[A-Za-z0-9][A-Za-z0-9-]*:[A-Za-z0-9][A-Za-z0-9_./-]*$"), branchName("^[A-Za-z0-9][A-Za-z0-9_./-]*$");
    if (!repo.match(request.repo).hasMatch() || !head.match(request.head).hasMatch())
        return fail("Use a darlinghq target repository and an owner:branch head.");
    if (request.title.trimmed().isEmpty() || request.title.contains('\n') || request.body.trimmed().isEmpty()) return fail("A one-line title and a body are required.");
    if (gitProgram.isEmpty() || ghProgram.isEmpty() || ghProgram.contains('\'')) return fail("Git and GitHub CLI are required.");
    if (!request.change.error.isEmpty()) return fail("The agent's changes cannot be used: " + request.change.error);
    const QByteArray &patch = request.change.patch;
    if (patch.isEmpty() || patch.size() > AgentHarvest::PatchLimit) return fail("The patch is empty or larger than 1 MiB.");
    if (patch.contains('\0')) return fail("The patch contains NUL bytes.");
    if (request.verified.tree.isEmpty() || request.verified.summary.trimmed().isEmpty()) return fail("The fix was not verified.");
    if (request.verified.tree != request.change.tree) return fail("The verified tree is not the tree that was shown.");
    static const QRegularExpression commitId("\\A[0-9a-f]{40}\\z");
    if (!commitId.match(request.base).hasMatch()) return fail("The commit the patch was made against must be a full commit id.");
    if (!QDir().mkpath(LauncherDiscovery::dataRoot())) return fail("Cannot create the launcher data directory.");
    work = std::make_unique<QTemporaryDir>(LauncherDiscovery::dataRoot() + "/pr-XXXXXX");
    if (!work->isValid()) return fail("Cannot prepare the private submission directory.");
    owner = std::make_unique<QLockFile>(work->filePath("owner.lock"));
    owner->setStaleLockTime(0);
    if (!owner->tryLock(0)) return fail("Cannot lock the private submission directory.");
    QByteArray out;
    if (!run(gitProgram, {"config", "--global", "--get", "user.name"}, &out, GhTimeoutMs, true)) return fail("Set your git identity first (git config --global user.name).");
    userName = QString::fromUtf8(out).trimmed();
    if (!run(gitProgram, {"config", "--global", "--get", "user.email"}, &out, GhTimeoutMs, true)) return fail("Set your git identity first (git config --global user.email).");
    userEmail = QString::fromUtf8(out).trimmed();
    if (!gh({"api", "repos/" + request.repo}, &out)) return fail("Cannot read " + request.repo + ": " + processError);
    baseBranch = object(out).value("default_branch").toString();
    if (!branchName.match(baseBranch).hasMatch()) return fail("Cannot determine the default branch of " + request.repo + ".");
    // A blobless fetch into an index without a worktree: only the files the patch touches are downloaded.
    if (!run(gitProgram, {"init", "-q", "--template=", work->filePath("repo")}, nullptr, GhTimeoutMs) || !git({"remote", "add", "target", targetUrl})
        || !git({"fetch", "-q", "--no-tags", "--filter=blob:none", "target", "refs/heads/" + baseBranch}) || !git({"rev-parse", "FETCH_HEAD"}, &out))
        return fail("Cannot fetch " + baseBranch + " of " + request.repo + ": " + processError);
    tipSha = QString::fromUtf8(out).trimmed();
    if (!git({"merge-base", "--is-ancestor", request.base, tipSha}))
        return fail("The commit the patch was made against, " + request.base + ", is not in the history of " + baseBranch + " of " + request.repo + (processError.isEmpty() ? QString(".") : ": " + processError));
    if (!git({"update-ref", "--no-deref", "HEAD", request.base}) || !git({"read-tree", request.base})) return fail("Cannot read the base commit: " + processError);
    if (!git({"apply", "--cached", "--whitespace=nowarn", "-"}, nullptr, patch)) return fail("The patch does not apply to " + request.repo + ": " + processError);
    if (!git({"diff", "--cached", "--numstat", "-z", "--no-renames"}, &out)) return fail("Cannot inspect the applied patch: " + processError);
    for (const QByteArray &entry : out.split('\0'))
        if (entry.startsWith("-\t")) return fail("Git shows no text for a changed file (binary, or a -diff attribute): " + QString::fromUtf8(entry.split('\t').value(2)));
    if (!git({"diff", "--cached", "--raw", "-z", "--no-renames"}, &out)) return fail("Cannot inspect the applied patch: " + processError);
    const QList<QByteArray> raw = out.split('\0');
    for (int i = 0; i + 1 < raw.size(); i += 2) {
        const QByteArray modes = raw[i].left(15); // ":100644 100644"
        const QString path = QString::fromUtf8(raw[i + 1]), name = path.section('/', -1).toLower();
        if (modes.contains("160000")) return fail("The patch changes a submodule: " + path);
        if (modes.contains("120000")) return fail("The patch changes a symlink: " + path);
        if (name == ".gitattributes" || name == ".gitmodules") return fail("The patch changes " + path + ".");
        changed << path;
    }
    if (!git({"diff", "--cached", "--text", "--no-renames", "--no-color", "--no-ext-diff", "--no-textconv", "-U0"}, &out)) return fail("Cannot inspect the applied patch: " + processError);
    QString added = changed.join('\n');
    for (const QString &line : QString::fromUtf8(out).split('\n'))
        if (line.startsWith('+')) added += '\n' + line.mid(1);
    for (const auto &[what, text] : {std::pair{"title", request.title}, std::pair{"body", request.body}, std::pair{"branch name", request.head.section(':', 1)},
                                    std::pair{"verification summary", request.verified.summary}, std::pair{"patch", added}}) {
        const QString found = personalData(text);
        if (!found.isEmpty()) return fail(QString("Not sent: the ") + what + " contains " + found + ".");
    }
    if (!git({"write-tree", "--missing-ok"}, &out)) return fail("Cannot commit the patch: " + processError);
    treeId = QString::fromUtf8(out).trimmed();
    if (treeId != request.verified.tree) return fail("The patch gives another tree than the one shown and verified.");
    if (!git({"commit-tree", treeId, "-p", request.base, "-m", request.title, "-m", request.body}, &out)) return fail("Cannot commit the patch: " + processError);
    const QString commit = QString::fromUtf8(out).trimmed();
    if (!git({"show", "--text", "--format=fuller", "--no-renames", "--no-ext-diff", "--no-textconv", "--no-color", commit}, &out)) return fail("Cannot show the commit: " + processError);
    sha = commit; shown = visible(QString::fromUtf8(out));
    prBody = request.verified.summary + "\n\n" + request.body; // first, so that markup in the agent's text cannot hide it
    return true;
}
PrSubmission::Outcome PrSubmission::submit(const QString &confirmedCommit, const QString &confirmedTree) {
    const Outcome outcome = publish(confirmedCommit, confirmedTree);
    LauncherLog::write("pr", request.repo + " " + request.head + " " + sha + ": " + outcome.message());
    return outcome;
}
PrSubmission::Outcome PrSubmission::publish(const QString &confirmedCommit, const QString &confirmedTree) {
    auto refuse = [](const QString &reason) { return Outcome{{}, reason + " No PR submitted."}; };
    if (sha.isEmpty() || confirmedCommit != sha || confirmedTree != treeId) return refuse("The confirmed commit is not the prepared one.");
    const QString owner = request.head.section(':', 0, 0), branch = request.head.section(':', 1), fork = owner + '/' + request.repo.section('/', 1);
    QByteArray out;
    if (!gh({"api", "user", "--jq", ".login"}, &out)) return refuse("Cannot read the GitHub account: " + processError);
    const QString login = QString::fromUtf8(out).trimmed();
    if (login.compare(owner, Qt::CaseInsensitive) != 0) return refuse("Head owner " + owner + " is not the signed-in GitHub account " + login + ".");
    if (!gh({"api", "repos/" + fork}, &out)) {
        if (!processError.contains("HTTP 404")) return refuse("Cannot read " + fork + ": " + processError);
        const QString kept = keep(branch);
        return refuse("You have no fork of " + request.repo + " (" + fork + " was not found). Nothing was sent, and the launcher creates no repositories. "
                      + (kept.isEmpty() ? QString("The commit could not be kept.") : "The finished commit " + sha + " is kept in " + kept + "/repo (branch " + branch + ") and the patch in " + kept + "/change.patch."));
    }
    const QJsonObject head = object(out);
    if (!gh({"api", "repos/" + request.repo}, &out)) return refuse("Cannot read " + request.repo + ": " + processError);
    const QJsonObject target = object(out);
    for (const auto &[name, repo] : {std::pair(fork, head), std::pair(request.repo, target)}) {
        const QString actual = repo.value("full_name").toString();
        if (actual.compare(name, Qt::CaseInsensitive) != 0) return refuse(name + " resolves to '" + actual + "'; it may have been renamed or transferred.");
    }
    if (!head.value("fork").toBool() || networkRoot(head).isEmpty() || networkRoot(head).compare(networkRoot(target), Qt::CaseInsensitive) != 0)
        return refuse(fork + " is not a fork in the same network as " + request.repo + ".");
    const QString ref = "refs/heads/" + branch;
    // What is about to be pushed must still be what was shown and verified.
    if (!git({"rev-parse", sha + "^{commit}", sha + "^{tree}"}, &out) || QString::fromUtf8(out).trimmed() != confirmedCommit + '\n' + request.verified.tree)
        return refuse("The prepared commit no longer matches what was shown.");
    if (!git({"ls-remote", forkUrl, ref}, &out)) return refuse("Cannot read the fork's branches: " + processError);
    if (out.isEmpty()) { if (!git({"push", "-q", forkUrl, sha + ':' + ref})) return refuse("Cannot push to " + fork + ": " + processError); }
    else if (!out.startsWith((sha + '\t').toUtf8())) return refuse(fork + " already has a branch " + branch + " with another commit. If an earlier attempt "
                                                                       "left it there, you added nothing to it and no PR uses it, delete that branch on GitHub and try again.");
    if (!gh({"api", "repos/" + request.repo + "/compare/" + baseBranch + "..." + request.head}, &out)) return refuse("Cannot compare the pushed branch: " + processError);
    const QJsonObject compared = object(out);
    const QJsonArray commits = compared.value("commits").toArray();
    if (compared.value("total_commits").toInt(-1) != 1 || commits.size() != 1 || commits[0].toObject().value("sha").toString() != sha)
        return refuse("The PR would not contain exactly the confirmed commit on top of " + request.repo + "'s " + baseBranch + ".");
    const QString body = work->filePath("body");
    if (!writeAll(body, prBody.toUtf8())) return refuse("Cannot write the PR body.");
    if (!gh({"pr", "create", "--draft", "--repo", request.repo, "--base", baseBranch, "--head", request.head, "--title", request.title, "--body-file", body}, &out))
        return {{}, "PR creation failed. Check " + request.repo + " for a PR from " + request.head + " before retrying: " + processError};
    const QString url = QString::fromUtf8(out).trimmed().section('\n', -1);
    if (!url.startsWith("https://")) return {{}, "gh reported no PR URL. Check " + request.repo + " for a PR from " + request.head + "."};
    if (!gh({"pr", "view", url, "--json", "headRefOid,isDraft"}, &out)) return {url, "WARNING: the PR was created but could not be read back: " + processError};
    const QJsonObject created = object(out);
    if (created.value("headRefOid").toString() != sha) return {url, "WARNING: the PR head is not the confirmed commit " + sha + "."};
    if (!created.value("isDraft").toBool()) return {url, "WARNING: the PR is not a draft."};
    return {url, {}};
}
