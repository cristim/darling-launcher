// SPDX-License-Identifier: GPL-3.0-or-later
#include "prsubmit.h"
#include <QDir>
#include <QFile>
#include <QLockFile>
#include <QProcess>
#include <QScopeGuard>
#include <QSysInfo>
#include <QtTest>

namespace {
// Fake gh: state is files in $ROOT/gh; "fail" names the second argument of the call that must exit 1 after answering.
const char *FakeGh = R"SH(#!/bin/sh
d=$ROOT/gh
printf '%s\n' "$*" >> "$d/calls"
pushed() { git --git-dir="$ROOT/fork.git" rev-parse -q --verify refs/heads/fix; }
printf '%s|%s|%s' "$HTTPS_PROXY" "$GH_HOST" "$GH_REPO" > "$d/env"
answer() { if [ -f "$d/$1" ]; then sed "s/SHA/$(pushed)/g" "$d/$1"; else echo "$2"; fi; }
case "$1 $2" in
 'api user') answer user me;;
 api*/compare/*) answer compare.json "$(printf '{"total_commits":1,"commits":[{"sha":"%s"}]}' "$(pushed)")";;
 'api repos/me/'*) answer fork.json '{"full_name":"me/fixture","fork":true,"source":{"full_name":"darlinghq/fixture"}}';;
 api*) answer target.json '{"full_name":"darlinghq/fixture","fork":false,"default_branch":"main"}';;
 'pr create') answer create https://example.invalid/pull/1;;
 'pr view') answer view.json "$(printf '{"headRefOid":"%s","isDraft":true}' "$(pushed)")";;
esac
[ "$2" != "$(cat "$d/fail" 2>/dev/null)" ] || { cat "$d/stderr" >&2 2>/dev/null; exit 1; }
)SH";
QByteArray change(const QByteArray &from = "old", const QByteArray &to = "new") {
    return "diff --git a/file.txt b/file.txt\n--- a/file.txt\n+++ b/file.txt\n@@ -1 +1 @@\n-" + from + "\n+" + to + "\n";
}
QByteArray added(const QByteArray &path, const QByteArray &mode = "100644", const QByteArray &line = "x") {
    return "diff --git a/" + path + " b/" + path + "\nnew file mode " + mode + "\n--- /dev/null\n+++ b/" + path + "\n@@ -0,0 +1 @@\n+" + line + "\n";
}
}
class PrSubmitTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> root;
    QByteArray path = qgetenv("PATH");
    QString at(const QString &name) const { return root->filePath(name); }
    bool write(const QString &name, const QByteArray &data) { QFile f(at(name)); return f.open(QIODevice::WriteOnly) && f.write(data) == data.size(); }
    QString git(const QStringList &args) {
        QProcess p; p.setWorkingDirectory(root->path()); p.start("git", args);
        if (!p.waitForFinished() || p.exitCode() != 0) qWarning("git %s: %s", qPrintable(args.join(' ')), p.readAllStandardError().constData());
        return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    }
    QByteArray calls() { QFile f(at("gh/calls")); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }
    QString head() { return git({"--git-dir=seed/.git", "rev-parse", "HEAD"}); }
    // The tree the patch gives on base, as the harvest step would report it.
    QString treeOf(const QByteArray &patch, const QString &base) {
        const auto restore = qScopeGuard([] { qunsetenv("GIT_INDEX_FILE"); });
        qputenv("GIT_INDEX_FILE", at("tree.index").toUtf8());
        if (!write("tree.patch", patch)) return {};
        git({"-C", "seed", "--git-dir=.git", "read-tree", base});
        QProcess apply; apply.setWorkingDirectory(at("seed")); apply.start("git", {"--git-dir=.git", "apply", "--cached", at("tree.patch")}); apply.waitForFinished();
        return git({"-C", "seed", "--git-dir=.git", "write-tree"});
    }
    PrSubmission::Request request(const QByteArray &patch, QString base = {}) {
        if (base.isEmpty()) base = head();
        const QString tree = treeOf(patch, base);
        return {"darlinghq/fixture", "me:fix", "fixture: repair", "Synthetic body", {patch, tree}, base, {tree, "Synthetic summary"}};
    }
    bool nothingLeft() { return !calls().contains("pr create") && git({"--git-dir=fork.git", "for-each-ref", "refs/heads/fix"}).isEmpty(); }
    PrSubmission submission(const PrSubmission::Request &r) { return PrSubmission(r, "file://" + at("target.git"), "file://" + at("fork.git")); }
private slots:
    void init() {
        root = std::make_unique<QTemporaryDir>(); QVERIFY(root->isValid() && QDir().mkpath(at("bin")) && QDir().mkpath(at("gh")));
        qputenv("HOME", root->path().toUtf8()); qputenv("ROOT", root->path().toUtf8()); qunsetenv("XDG_CONFIG_HOME"); qputenv("PATH", path);
        QVERIFY(write(".gitconfig", "[user]\nname = Fixture User\nemail = user@example.invalid\n"));
        git({"init", "-q", "-b", "main", "seed"}); QVERIFY(write("seed/file.txt", "old\n"));
        QVERIFY(write("seed/.gitmodules", "") && write("seed/.gitattributes", "*.sec -diff\n") && write("seed/x.sec", "s\n")); git({"-C", "seed", "add", "."}); git({"-C", "seed", "commit", "-q", "-m", "seed"});
        git({"clone", "-q", "--bare", "seed", "target.git"}); git({"clone", "-q", "--bare", "seed", "fork.git"}); git({"--git-dir=target.git", "config", "uploadpack.allowFilter", "true"});
        QVERIFY(write("bin/gh", FakeGh)); QVERIFY(QFile::setPermissions(at("bin/gh"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("PATH", at("bin").toUtf8() + ':' + path);
    }
    void cleanupTestCase() { qputenv("PATH", path); }
    void publishesExactlyTheShownCommitAsADraft() {
        // Neither inherited GIT_* variables nor the user's global config may reach the private clone.
        QVERIFY(QDir().mkpath(at("hooks"))); QVERIFY(write("hooks/pre-commit", "#!/bin/sh\nexit 1\n")); QFile::setPermissions(at("hooks/pre-commit"), QFile::ReadOwner | QFile::ExeOwner);
        QVERIFY(write(".gitconfig", "[user]\nname = Fixture User\nemail = user@example.invalid\n[core]\nhooksPath = " + at("hooks").toUtf8() + "\n"));
        const QList<QByteArray> set{"GIT_DIR", "HTTPS_PROXY", "GH_HOST", "GH_REPO"};
        const auto restore = qScopeGuard([set] { for (const auto &name : set) qunsetenv(name); });
        qputenv("GIT_DIR", at("seed/.git").toUtf8()); qputenv("HTTPS_PROXY", "http://proxy.invalid:8080"); qputenv("GH_HOST", "evil.invalid"); qputenv("GH_REPO", "evil/repo");
        auto pr = submission(request(change()));
        QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(pr.review().contains(pr.commit()) && pr.review().contains("+new"));
        QVERIFY2(pr.review().contains("PR body:\nSynthetic summary\n\nSynthetic body\n") && !pr.review().contains("not the tip"), qPrintable(pr.review()));
        QVERIFY(!calls().contains("pr create"));
        const auto outcome = pr.submit(pr.commit(), pr.tree());
        QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error)); QCOMPARE(outcome.url, QString("https://example.invalid/pull/1"));
        qunsetenv("GIT_DIR");
        QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "refs/heads/fix"}), pr.commit());
        QCOMPARE(git({"--git-dir=fork.git", "rev-list", "--count", "main..fix"}), QString("1"));
        QCOMPARE(git({"--git-dir=fork.git", "log", "-1", "--format=%an <%ae>", "fix"}), QString("Fixture User <user@example.invalid>"));
        QVERIFY(calls().contains("pr create --draft --repo darlinghq/fixture --base main --head me:fix "));
        { QFile env(at("gh/env")); QVERIFY(env.open(QIODevice::ReadOnly)); QCOMPARE(env.readAll(), QByteArray("http://proxy.invalid:8080||")); }
        QVERIFY2(pr.review().startsWith("Publishing makes your git author name and e-mail address public, in the commit:\n  Name: Fixture User\n  E-mail: user@example.invalid\n"), qPrintable(pr.review()));
        QVERIFY2(pr.review().contains("PR base: main at " + git({"--git-dir=target.git", "rev-parse", "main"})) && pr.review().contains("may start CI runs on your fork"), qPrintable(pr.review()));
        QVERIFY(!calls().contains("pr ready") && !calls().contains("pr merge"));
        // A retry finds the same content on the branch and does not refuse it.
        { const auto sent = pr.submit(pr.commit(), pr.tree()); QVERIFY2(sent.error.isEmpty(), qPrintable(sent.error)); }
    }
    void leavesAUsersCloneUntouched() {
        git({"clone", "-q", at("target.git"), "userclone"});
        auto state = [this] { return git({"-C", "userclone", "for-each-ref"}) + git({"-C", "userclone", "count-objects", "-v"}) + git({"-C", "userclone", "config", "--local", "--list"}); };
        const QString before = state();
        qputenv("GIT_DIR", at("userclone/.git").toUtf8()); const auto restore = qScopeGuard([] { qunsetenv("GIT_DIR"); });
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        { const auto sent = pr.submit(pr.commit(), pr.tree()); QVERIFY2(sent.error.isEmpty(), qPrintable(sent.error)); }
        qunsetenv("GIT_DIR");
        QCOMPARE(state(), before); QVERIFY(!QFileInfo::exists(at("userclone/.git/shallow")));
        // The private clone borrows nothing and is not cut off in depth.
        const QStringList clones = QDir(at(".darling-launcher")).entryList({"pr-*"}, QDir::Dirs);
        QCOMPARE(clones.size(), 1);
        const QString own = at(".darling-launcher/" + clones.first() + "/repo/.git/");
        QVERIFY(QFileInfo(own + "objects").isDir() && !QFileInfo(own + "objects").isSymLink());
        QVERIFY(!QFileInfo::exists(own + "objects/info/alternates") && !QFileInfo::exists(own + "shallow"));
    }
    void publishesWhenTheForkIsBehindTheTarget() {
        QVERIFY(write("seed/later", "x\n")); git({"-C", "seed", "add", "later"}); git({"-C", "seed", "commit", "-q", "-m", "later"}); git({"-C", "seed", "push", "-q", at("target.git"), "main"});
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        const auto outcome = pr.submit(pr.commit(), pr.tree()); QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error));
        QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "fix~1"}), git({"--git-dir=target.git", "rev-parse", "main"}));
    }
    // The patch as the harvest step hands it over: its lists are shown, and the commit carries the harvest's tree.
    void publishesAHarvestedWorkspace() {
        git({"clone", "-q", at("target.git"), "clean"});
        const QString base = git({"-C", "clean", "rev-parse", "HEAD"}); QString error;
        QVERIFY(QDir().mkpath(at("ws"))); QVERIFY2(AgentHarvest::prepare(at("clean"), base, at("ws"), &error), qPrintable(error));
        QVERIFY(write("ws/source/file.txt", "new\n") && write("ws/source/new.o", QByteArray("\0\1", 2)) && write("ws/source/.gitignore", "*.tmp\n"));
        auto r = request({}, base); r.change = AgentHarvest::patch(at("clean"), base, at("ws")); QVERIFY2(r.change.error.isEmpty(), qPrintable(r.change.error));
        r.verified.tree = r.change.tree;
        auto pr = submission(r); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QCOMPARE(pr.tree(), r.change.tree);
        QVERIFY2(pr.review().contains("Check these changes") && pr.review().contains("Left out of the patch") && pr.review().contains("new.o"), qPrintable(pr.review()));
        r.change.error = "Binary change to a tracked file: x"; auto refused = submission(r);
        QVERIFY(!refused.prepare()); QVERIFY(refused.error().contains("Binary change to a tracked file"));
    }
    void refusesWhatWasNotVerified_data() {
        QTest::addColumn<QString>("field"); QTest::addColumn<QString>("value"); QTest::addColumn<QString>("error");
        const QString empty = "was not verified", other(40, '2'), shown = "not the tree that was shown";
        QTest::newRow("no-verification") << "both" << "" << empty;
        QTest::newRow("no-verified-tree") << "verified" << "" << empty;
        QTest::newRow("no-summary") << "summary" << "" << empty;
        QTest::newRow("blank-summary") << "summary" << " \n" << empty;
        QTest::newRow("other-verified-tree") << "verified" << other << shown;
        QTest::newRow("other-shown-tree") << "shown" << other << shown;
        QTest::newRow("no-shown-tree") << "shown" << "" << shown;
        QTest::newRow("patch-gives-another-tree") << "trees" << other << "gives another tree";
        QTest::newRow("no-base") << "base" << "" << "full commit id";
        QTest::newRow("branch-as-base") << "base" << "main" << "full commit id";
        QTest::newRow("unknown-base") << "base" << other << "not in the history of main";
    }
    void refusesWhatWasNotVerified() {
        QFETCH(QString, field); QFETCH(QString, value); QFETCH(QString, error);
        auto r = request(change());
        if (field == "both") r.verified = {};
        else if (field == "trees") r.verified.tree = r.change.tree = value;
        else (field == "verified" ? r.verified.tree : field == "summary" ? r.verified.summary : field == "shown" ? r.change.tree : r.base) = value;
        auto pr = submission(r);
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains(error), qPrintable(pr.error()));
        QVERIFY(pr.submit(pr.commit(), pr.tree()).error.contains("not the prepared one")); QVERIFY(nothingLeft());
    }
    // The target has both commits, but the default branch does not lead to them.
    void refusesABaseOutsideTheDefaultBranch() {
        const QString main = head();
        git({"-C", "seed", "checkout", "-q", "-b", "side"}); QVERIFY(write("seed/side", "x\n")); git({"-C", "seed", "add", "side"}); git({"-C", "seed", "commit", "-q", "-m", "side"});
        const QString side = head();
        git({"-C", "seed", "push", "-q", at("target.git"), "side"}); git({"-C", "seed", "checkout", "-q", "main"});
        QVERIFY(side != main);
        auto pr = submission(request(change(), side));
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains("not in the history of main"), qPrintable(pr.error()));
        QVERIFY(nothingLeft());
    }
    void putsTheCommitOnAnOlderBase() {
        const QString base = head();
        QVERIFY(write("seed/later", "x\n")); git({"-C", "seed", "add", "later"}); git({"-C", "seed", "commit", "-q", "-m", "later"}); git({"-C", "seed", "push", "-q", at("target.git"), "main"});
        const auto r = request(change(), base);
        auto pr = submission(r); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QCOMPARE(pr.tree(), r.change.tree);
        QVERIFY2(pr.review().contains("PR base: main at " + head()) && pr.review().contains("made against " + base + ", which is not the tip of main"), qPrintable(pr.review()));
        const auto outcome = pr.submit(pr.commit(), pr.tree()); QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error));
        QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "fix~1"}), base);
        QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "fix^{tree}"}), r.change.tree);
        QCOMPARE(git({"--git-dir=fork.git", "rev-list", "--count", base + "..fix"}), QString("1"));
    }
    // The stored commit is swapped for one with another tree after the user saw it.
    void refusesACommitChangedAfterReview() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        const QString clones = at(".darling-launcher/"), repo = clones + QDir(clones).entryList({"pr-*"}, QDir::Dirs).value(0) + "/repo";
        const QString other = git({"-C", repo, "-c", "user.name=x", "-c", "user.email=x@example.invalid", "commit-tree", pr.commit() + "~1^{tree}", "-p", pr.commit() + "~1", "-m", "other"});
        auto object = [&repo](const QString &id) { return repo + "/.git/objects/" + id.left(2) + '/' + id.mid(2); };
        QVERIFY(QFile::remove(object(pr.commit())) && QFile::copy(object(other), object(pr.commit())));
        const auto outcome = pr.submit(pr.commit(), pr.tree());
        QVERIFY2(outcome.error.contains("no longer matches"), qPrintable(outcome.error)); QVERIFY(nothingLeft());
    }
    void refusesAnotherTreeThanShown() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(pr.submit(pr.commit(), pr.commit()).error.contains("not the prepared one")); QVERIFY(nothingLeft());
    }
    void keepsTheCommitWhenThereIsNoFork() {
        QString kept;
        {
            auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
            QVERIFY(write("gh/fail", "repos/me/fixture") && write("gh/stderr", "gh: Not Found (HTTP 404)"));
            const auto outcome = pr.submit(pr.commit(), pr.tree());
            QVERIFY2(outcome.error.contains("You have no fork of darlinghq/fixture") && outcome.error.contains("Nothing was sent"), qPrintable(outcome.error));
            kept = QDir(at(".darling-launcher")).entryList({"pr-*"}, QDir::Dirs).value(0);
            QVERIFY(!kept.isEmpty() && outcome.error.contains(kept));
            QCOMPARE(git({"--git-dir=.darling-launcher/" + kept + "/repo/.git", "rev-parse", "fix"}), pr.commit());
        }
        PrSubmission::sweep();
        QVERIFY(QFileInfo::exists(at(".darling-launcher/" + kept + "/change.patch")));
        QVERIFY(!calls().contains("repo fork") && !calls().contains("-X") && !calls().contains("pr create"));
        QCOMPARE(git({"--git-dir=fork.git", "for-each-ref", "refs/heads/fix"}), QString());
    }
    void refusesPersonalData_data() {
        QTest::addColumn<QString>("field"); QTest::addColumn<QString>("value"); QTest::addColumn<QString>("found");
        QTest::newRow("home-in-title") << "title" << "crash at /home/someone/x" << "title contains a home folder path";
        QTest::newRow("mail-in-body") << "body" << "ask a.person@example.org" << "body contains an e-mail address";
        QTest::newRow("token-in-body") << "body" << "ghp_" "abcdefghijklmnopqrstuvwxyz0123" << "body contains a token";
        QTest::newRow("user-in-branch") << "head" << "me:zebulon" << "branch name contains your user name";
        QTest::newRow("host-in-body") << "body" << "built on " + QSysInfo::machineHostName() << "body contains this computer's name";
        QTest::newRow("home-in-summary") << "summary" << "ran /home/someone/app" << "verification summary contains a home folder path";
        QTest::newRow("home-in-patch") << "patch" << "/Users/someone/Library" << "patch contains a home folder path";
    }
    void refusesPersonalData() {
        QFETCH(QString, field); QFETCH(QString, value); QFETCH(QString, found);
        const auto user = qgetenv("USER"); const auto restore = qScopeGuard([=] { qputenv("USER", user); }); qputenv("USER", "zebulon");
        auto r = request(change("old", field == "patch" ? value.toUtf8() : QByteArray("new")));
        if (field != "patch") (field == "title" ? r.title : field == "body" ? r.body : field == "summary" ? r.verified.summary : r.head) = value;
        auto pr = submission(r);
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains(found), qPrintable(pr.error()));
        QVERIFY(PrSubmission::personalData("Resources/icon@2x.png under /Users/Shared by darling-dyld").isEmpty());
    }
    void showsHiddenCharacters() {
        auto pr = submission(request(change("old", "a\xe2\x80\xae" "b\r"))); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY2(pr.review().contains("+a<U+202E>b<U+000D>"), qPrintable(pr.review()));
    }
    void refusesThePatch_data() {
        QTest::addColumn<QByteArray>("patch"); QTest::addColumn<QString>("reason");
        QTest::newRow("binary") << QByteArray("diff --git a/b.bin b/b.bin\nnew file mode 100644\nindex 0000000..1111111\nBinary files /dev/null and b/b.bin differ\n") << "binary patch";
        QTest::newRow("nul-hunk") << change("old", QByteArray("n\0w", 3)) << "NUL bytes";
        QTest::newRow("diff-attribute") << QByteArray("diff --git a/x.sec b/x.sec\n--- a/x.sec\n+++ b/x.sec\n@@ -1 +1 @@\n-s\n+hidden\n") << "shows no text";
        QTest::newRow("symlink") << added("link", "120000", "/etc/passwd") << "a symlink";
        QTest::newRow("submodule") << added("sub", "160000", "Subproject commit 1111111111111111111111111111111111111111") << "a submodule";
        QTest::newRow("outside-tree") << added("../escape") << "invalid path";
        QTest::newRow("dot-git") << added(".GIT/hooks/x") << "invalid path";
        QTest::newRow("gitattributes") << added("dir/.gitattributes") << "changes dir/.gitattributes";
        QTest::newRow("gitmodules") << added("dir/.GitModules") << "changes dir/.GitModules";
        QTest::newRow("gitmodules-renamed-away") << QByteArray("diff --git a/.gitmodules b/moved\nsimilarity index 100%\nrename from .gitmodules\nrename to moved\n") << "changes .gitmodules";
        QTest::newRow("empty") << QByteArray() << "empty or larger";
        QTest::newRow("too-large") << added("big", "100644", QByteArray(2 * AgentHarvest::PatchLimit, 'x')) << "larger than 1 MiB";
        QTest::newRow("does-not-apply") << change("never-there") << "does not apply";
    }
    void refusesThePatch() {
        QFETCH(QByteArray, patch); QFETCH(QString, reason);
        auto pr = submission(request(patch));
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains(reason), qPrintable(pr.error()));
        QVERIFY(pr.submit(pr.commit(), pr.tree()).error.contains("not the prepared one")); QVERIFY(!calls().contains("pr create"));
    }
    void refusesTheRequest_data() {
        QTest::addColumn<QString>("field"); QTest::addColumn<QString>("value"); QTest::addColumn<QString>("error");
        const QString names = "darlinghq target repository", text = "title and a body";
        QTest::newRow("vibedarling-target") << "repo" << "VibeDarling/fixture" << names;
        QTest::newRow("head-without-owner") << "head" << "fix" << names;
        QTest::newRow("head-with-option") << "head" << "me:-f" << names;
        QTest::newRow("no-title") << "title" << " " << text;
        QTest::newRow("two-line-title") << "title" << "a\nb" << text;
        QTest::newRow("no-body") << "body" << "" << text;
        QTest::newRow("no-name") << "config" << "[user]\nemail = a@example.invalid\n" << "user.name";
        QTest::newRow("no-email") << "config" << "[user]\nname = a\n" << "user.email";
    }
    void refusesTheRequest() {
        QFETCH(QString, field); QFETCH(QString, value); QFETCH(QString, error);
        auto r = request(change());
        if (field == "config") QVERIFY(write(".gitconfig", value.toUtf8()));
        else (field == "repo" ? r.repo : field == "head" ? r.head : field == "title" ? r.title : r.body) = value;
        auto pr = submission(r);
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains(error), qPrintable(pr.error()));
    }
    void refusesTheBase_data() {
        QTest::addColumn<QString>("file"); QTest::addColumn<QByteArray>("answer"); QTest::addColumn<QString>("error");
        QTest::newRow("target-check-fails") << "fail" << QByteArray("repos/darlinghq/fixture") << "Cannot read darlinghq/fixture";
        QTest::newRow("no-default-branch") << "target.json" << QByteArray("{}") << "default branch";
        QTest::newRow("option-as-branch") << "target.json" << QByteArray(R"({"default_branch":"-x"})") << "default branch";
        QTest::newRow("absent-branch") << "target.json" << QByteArray(R"({"default_branch":"gone"})") << "Cannot fetch gone";
    }
    void refusesTheBase() {
        QFETCH(QString, file); QFETCH(QByteArray, answer); QFETCH(QString, error);
        QVERIFY(write("gh/" + file, answer));
        auto pr = submission(request(change()));
        QVERIFY(!pr.prepare()); QVERIFY2(pr.error().contains(error), qPrintable(pr.error()));
    }
    void reportsAnUnreachableFork() {
        const auto r = request(change());
        PrSubmission pr(r, "file://" + at("target.git"), "file://" + at("missing.git")); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        const auto outcome = pr.submit(pr.commit(), pr.tree()); QVERIFY2(outcome.error.contains("fork's branches"), qPrintable(outcome.error)); QVERIFY(!calls().contains("pr create"));
    }
    void reportsARejectedPush() {
        QVERIFY(write("fork.git/hooks/pre-receive", "#!/bin/sh\nexit 1\n")); QVERIFY(QFile::setPermissions(at("fork.git/hooks/pre-receive"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        const auto outcome = pr.submit(pr.commit(), pr.tree()); QVERIFY2(outcome.error.contains("Cannot push"), qPrintable(outcome.error)); QVERIFY(!calls().contains("pr create"));
    }
    void refusesMissingNetworkNames() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(write("gh/fork.json", R"({"full_name":"me/fixture","fork":true,"source":"x"})")); QVERIFY(write("gh/target.json", R"({"full_name":"darlinghq/fixture","source":"y"})"));
        QVERIFY(pr.submit(pr.commit(), pr.tree()).error.contains("same network")); QVERIFY(!calls().contains("pr create"));
    }
    void sweepsOnlyAbandonedClones() {
        const QString data = at(".darling-launcher/");
        const QByteArray dead = "999999999\nfixture\n" + QSysInfo::machineHostName().toUtf8() + '\n';
        for (const char *name : {"pr-dead00", "pr-live00", "pr-nolock", "pr-toolong0", "keep"}) QVERIFY(QDir().mkpath(data + name));
        for (const char *name : {"pr-dead00", "pr-toolong0", "keep"}) QVERIFY(write(QString(".darling-launcher/") + name + "/owner.lock", dead));
        QVERIFY(QDir().mkpath(at("outside")) && write("outside/owner.lock", dead) && QFile::link(at("outside"), data + "pr-link00"));
        QLockFile live(data + "pr-live00/owner.lock"); QVERIFY(live.tryLock(0));
        PrSubmission::sweep();
        QVERIFY(!QFileInfo::exists(data + "pr-dead00"));
        for (const char *name : {"pr-live00", "pr-nolock", "pr-toolong0", "keep", "pr-link00/owner.lock"}) QVERIFY2(QFileInfo::exists(data + name), name);
    }
    // A retry reuses the commit, finds it on the branch and goes on to creation.
    void retriesWithTheSameCommit() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(write("gh/fail", "create"));
        const QString commit = pr.commit();
        QVERIFY(!pr.submit(commit, pr.tree()).error.isEmpty()); QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "fix"}), commit);
        QVERIFY(QFile::remove(at("gh/fail")));
        const auto outcome = pr.submit(commit, pr.tree()); QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error));
    }
    void refusesAnUnconfirmedCommit() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(pr.submit("0123456789012345678901234567890123456789", pr.tree()).error.contains("confirmed commit")); QVERIFY(!calls().contains("pr create"));
    }
    void refusesToOverwriteABranch() {
        const QString before = git({"--git-dir=fork.git", "rev-parse", "main"});
        git({"--git-dir=fork.git", "branch", "fix", "main"});
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        const QString error = pr.submit(pr.commit(), pr.tree()).error;
        QVERIFY2(error.contains("another commit") && error.contains("you added nothing to it") && error.contains("delete that branch on GitHub"), qPrintable(error)); QVERIFY(!calls().contains("pr create"));
        QCOMPARE(git({"--git-dir=fork.git", "rev-parse", "fix"}), before);
    }
    void checksGitHub_data() {
        QTest::addColumn<QString>("file"); QTest::addColumn<QByteArray>("answer"); QTest::addColumn<QString>("error"); QTest::addColumn<bool>("created");
        auto row = [](const char *name, const QString &file, const QByteArray &answer, const QString &error, bool created = false) { QTest::newRow(name) << file << answer << error << created; };
        row("foreign-head-owner", "user", "someone", "not the signed-in");
        row("sibling-fork-is-fine", "fork.json", R"({"full_name":"me/fixture","fork":true,"parent":{"full_name":"VibeDarling/fixture"},"source":{"full_name":"darlinghq/fixture"}})", "", true);
        row("unrelated-network", "fork.json", R"({"full_name":"me/fixture","fork":true,"source":{"full_name":"other/fixture"}})", "same network");
        row("not-a-fork", "fork.json", R"({"full_name":"me/fixture","fork":false,"source":{"full_name":"darlinghq/fixture"}})", "same network");
        row("fork-field-malformed", "fork.json", R"({"full_name":"me/fixture","fork":"true","source":{"full_name":"darlinghq/fixture"}})", "same network");
        row("source-malformed", "fork.json", R"({"full_name":"me/fixture","fork":true,"source":"darlinghq/fixture"})", "same network");
        row("fork-redirects", "fork.json", R"({"full_name":"me/renamed","fork":true,"source":{"full_name":"darlinghq/fixture"}})", "me/fixture resolves to 'me/renamed'");
        row("target-redirects", "target.json", R"({"full_name":"darlinghq/moved","default_branch":"main"})", "darlinghq/fixture resolves to 'darlinghq/moved'");
        row("extra-commit", "compare.json", R"({"total_commits":2,"commits":[{"sha":"a"},{"sha":"b"}]})", "exactly the confirmed commit");
        row("same-count-other-commit", "compare.json", R"({"total_commits":1,"commits":[{"sha":"0123456789012345678901234567890123456789"}]})", "exactly the confirmed commit");
        row("truncated-comparison", "compare.json", R"({"total_commits":300,"commits":[{"sha":"SHA"}]})", "exactly the confirmed commit");
        row("more-commits-than-total", "compare.json", R"({"total_commits":1,"commits":[{"sha":"SHA"},{"sha":"b"}]})", "exactly the confirmed commit");
        row("compare-check-fails", "fail", "repos/darlinghq/fixture/compare/main...me:fix", "Cannot compare");
        row("no-pr-url", "create", "done", "no PR URL", true);
        row("comparison-malformed", "compare.json", "{}", "exactly the confirmed commit");
        row("login-check-fails", "fail", "user", "GitHub account");
        row("fork-check-fails", "fail", "repos/me/fixture", "Cannot read me/fixture");
        row("target-check-fails", "fail", "repos/darlinghq/fixture", "Cannot read darlinghq/fixture");
        row("create-fails", "fail", "create", "before retrying", true);
        row("read-back-fails", "fail", "view", "could not be read back", true);
        row("other-head", "view.json", R"({"headRefOid":"x","isDraft":false})", "not the confirmed commit", true);
    }
    void checksGitHub() {
        QFETCH(QString, file); QFETCH(QByteArray, answer); QFETCH(QString, error); QFETCH(bool, created);
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(write("gh/" + file, answer));
        const auto outcome = pr.submit(pr.commit(), pr.tree());
        if (error.isEmpty()) QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error));
        else QVERIFY2(outcome.error.contains(error), qPrintable(outcome.error));
        QCOMPARE(calls().contains("pr create --draft "), created);
        if (file == "view.json" || answer == "view") QCOMPARE(outcome.url, QString("https://example.invalid/pull/1"));
    }
    void reportsAReadyPr() {
        auto pr = submission(request(change())); QVERIFY2(pr.prepare(), qPrintable(pr.error()));
        QVERIFY(write("gh/view.json", "{\"headRefOid\":\"" + pr.commit().toUtf8() + "\",\"isDraft\":false}"));
        const auto outcome = pr.submit(pr.commit(), pr.tree());
        QVERIFY(outcome.error.contains("not a draft")); QVERIFY(outcome.message().contains("https://example.invalid/pull/1"));
    }
};
QTEST_GUILESS_MAIN(PrSubmitTest)
#include "prsubmit_test.moc"
