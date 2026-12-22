// SPDX-License-Identifier: GPL-3.0-or-later
#include "prdialog.h"
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTextEdit>
#include <QtTest>

namespace {
// Fake gh: logs its calls; the files slow, logout and nofork steer it. moc takes a double slash in here for a comment
// and then misses the test class, so the shell joins the slashes.
const char *const kGh = R"SH(#!/bin/sh
d=$ROOT/gh; echo "$*" >> "$d/calls"
pushed() { git --git-dir="$ROOT/fork.git" for-each-ref --format='%(objectname)' refs/heads/fix; }
[ ! -e "$d/slow" ] || /usr/bin/sleep 1
case "$1 $2" in
 'api user') [ ! -e "$d/logout" ] || { echo 'not logged in' >&2; exit 1; }; echo me;;
 'search issues') echo '[{"number":7,"title":"same symbol","state":"open","url":"https:/''/github.com/darlinghq/fixture/pull/7","repository":{"nameWithOwner":"darlinghq/fixture"},"isPullRequest":true}]';;
 api*/compare/*) printf '{"total_commits":1,"commits":[{"sha":"%s"}]}' "$(pushed)";;
 'api repos/me/'*) [ ! -e "$d/nofork" ] || { echo 'HTTP 404' >&2; exit 1; }; echo '{"full_name":"me/fixture","fork":true,"source":{"full_name":"darlinghq/fixture"}}';;
 api*) echo '{"full_name":"darlinghq/fixture","fork":false,"default_branch":"main"}';;
 'pr create') echo https:/''/example.invalid/pull/1;;
 'pr view') printf '{"headRefOid":"%s","isDraft":true}' "$(pushed)";;
esac
)SH";
const QByteArray kPatch = "diff --git a/file.txt b/file.txt\n--- a/file.txt\n+++ b/file.txt\n@@ -1 +1 @@\n-old\n+new\n";
}

class PrDialogTest : public QObject {
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> root;
    QPointer<DraftPrDialog> dialog;
    const QByteArray path = qgetenv("PATH");

    QString at(const QString &name) const { return root->filePath(name); }
    bool write(const QString &name, const QByteArray &data) { QFile file(at(name)); return file.open(QIODevice::WriteOnly) && file.write(data) == data.size(); }
    QString git(const QStringList &args) {
        QProcess p;
        p.setWorkingDirectory(root->path());
        p.start("git", args);
        if (!p.waitForFinished() || p.exitCode() != 0) qWarning("git %s: %s", qPrintable(args.join(' ')), p.readAllStandardError().constData());
        return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    }
    QByteArray calls() const { QFile file(at("gh/calls")); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray(); }
    bool nothingSent() { return !calls().contains("pr create") && git({"--git-dir=fork.git", "for-each-ref", "refs/heads/fix"}).isEmpty(); }
    QPushButton *button(const char *name) const { return dialog->findChild<QPushButton *>(name); }
    QString status() const { return dialog->findChild<QLabel *>("draftPrStatus")->text(); }
    QString review() const { return dialog->findChild<QTextEdit *>("draftPrReview")->toPlainText(); }
    void open() {
        const QString base = git({"-C", "seed", "rev-parse", "HEAD"});
        QVERIFY(write("seed/file.txt", "new\n"));
        git({"-C", "seed", "add", "file.txt"});
        const QString tree = git({"-C", "seed", "write-tree"});
        dialog = new DraftPrDialog({"darlinghq/fixture", "fix/abc", QString::fromUtf8("fixture:\nrepair\u202e"), QString::fromUtf8("Agent's\u202e words\n\tindented"), {kPatch, tree}, base, {tree, "Tested summary"}}, {"_Symbol"},
                                   nullptr, "file://" + at("target.git"), "file://" + at("fork.git"));
        dialog->show();
    }
    void prepare() {
        button("prepareDraftPr")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->isBusy(), 30000);
    }

private slots:
    void init() {
        root = std::make_unique<QTemporaryDir>();
        QVERIFY(root->isValid() && QDir().mkpath(at("bin")) && QDir().mkpath(at("gh")));
        qputenv("HOME", root->path().toUtf8()); qputenv("ROOT", root->path().toUtf8()); qunsetenv("XDG_CONFIG_HOME");
        QVERIFY(write(".gitconfig", "[user]\nname = Fixture User\nemail = user@example.invalid\n"));
        git({"init", "-q", "-b", "main", "seed"});
        QVERIFY(write("seed/file.txt", "old\n"));
        git({"-C", "seed", "add", "."}); git({"-C", "seed", "commit", "-q", "-m", "seed"});
        git({"clone", "-q", "--bare", "seed", "target.git"}); git({"clone", "-q", "--bare", "seed", "fork.git"});
        git({"--git-dir=target.git", "config", "uploadpack.allowFilter", "true"});
        QVERIFY(write("bin/gh", kGh) && QFile::setPermissions(at("bin/gh"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("PATH", at("bin").toUtf8() + ':' + path);
    }
    void cleanup() { delete dialog.data(); qputenv("PATH", path); }

    void showsEverythingAndSendsOnlyOnTheSecondClick() {
        open();
        QVERIFY(!button("submitDraftPr")->isEnabled());
        QCOMPARE(dialog->findChild<QLineEdit *>("draftPrTitle")->text(), QString("fixture: repair"));
        QCOMPARE(dialog->findChild<QTextEdit *>("draftPrBody")->toPlainText(), QString("Agent's words\n\tindented"));
        prepare();
        const QString shown = review();
        for (const char *part : {"existing issue(s) or PR(s)", "darlinghq/fixture#7", "Fixture User", "user@example.invalid", "me:fix/abc", "Tested summary", "Agent's words", "+new"})
            QVERIFY2(shown.contains(part), qPrintable(part + ("\nmissing in:\n" + shown)));
        QVERIFY2(nothingSent(), calls().constData());
        button("submitDraftPr")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->isBusy(), 30000);
        QCOMPARE(status(), QString("Draft PR submitted: https://example.invalid/pull/1"));
        QVERIFY(calls().contains("pr create --draft --repo darlinghq/fixture --base main --head me:fix/abc "));
        QVERIFY(!button("submitDraftPr")->isEnabled() && !button("prepareDraftPr")->isEnabled());
    }
    void changedTextHasToBeShownAgain() {
        open(); prepare();
        QVERIFY2(button("submitDraftPr")->isEnabled(), qPrintable(status()));
        dialog->findChild<QLineEdit *>("draftPrTitle")->setText("fixture: better");
        QVERIFY(!button("submitDraftPr")->isEnabled() && review().isEmpty());
        prepare();
        QVERIFY(review().contains("Title: fixture: better"));
        dialog->findChild<QTextEdit *>("draftPrBody")->setPlainText("My words");
        QVERIFY(!button("submitDraftPr")->isEnabled() && review().isEmpty() && nothingSent());
    }
    void withoutAForkNothingIsSentOrCreated() {
        QVERIFY(write("gh/nofork", ""));
        open(); prepare();
        button("submitDraftPr")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->isBusy(), 30000);
        QVERIFY2(status().contains("You have no fork"), qPrintable(status()));
        QVERIFY2(nothingSent() && !calls().contains("repo fork") && !calls().contains("repo create"), calls().constData());
    }
    void anErrorLeavesNothingToSend() {
        QVERIFY(write("gh/logout", ""));
        open(); prepare();
        QVERIFY2(status().contains("not logged in") && status().contains("Nothing was sent"), qPrintable(status()));
        QVERIFY(!button("submitDraftPr")->isEnabled() && button("prepareDraftPr")->isEnabled() && nothingSent());
    }
    void staysOpenWhileItWorks() {
        QVERIFY(write("gh/slow", ""));
        open();
        button("prepareDraftPr")->click();
        QVERIFY(dialog->isBusy());
        dialog->close();
        QTest::keyClick(dialog.data(), Qt::Key_Escape);
        QVERIFY(dialog && dialog->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->isBusy(), 30000);
        dialog->close();
        QTRY_VERIFY(!dialog);
    }
};
QTEST_MAIN(PrDialogTest)
#include "prdialog_test.moc"
