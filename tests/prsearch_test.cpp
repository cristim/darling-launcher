// SPDX-License-Identifier: GPL-3.0-or-later
#include "prsearch.h"
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

class PrSearchTest : public QObject {
    Q_OBJECT
private slots:
    void onlyFileNamesAndTheSymbolAreSent() {
        const auto user = qgetenv("USER"); const auto restore = qScopeGuard([=] { qputenv("USER", user); }); qputenv("USER", "zebulon");
        QCOMPARE(PrSearch::terms("-[NSFoo barWith:baz:]", {"/home/someone/src/Foo.m", "zebulon.txt", "a b/c@d.c", "Foo.m", ""}), QStringList({"NSFoo barWith baz", "Foo.m"}));
        QCOMPARE(PrSearch::terms("_Sym", {"a.c", "b.c", "c.c", "d.c", "e.c", "f.c", "g.c"}).size(), 6);
        QCOMPARE(PrSearch::terms("crash in /home/someone", {}), QStringList());
    }
    void searches_data() {
        QTest::addColumn<QString>("repo"); QTest::addColumn<QString>("answer"); QTest::addColumn<int>("found"); QTest::addColumn<QString>("summary");
        const QString one = "echo '[{\"number\":3,\"title\":\"t\",\"state\":\"open\",\"url\":\"https://github.com/darlinghq/x/pull/3\",\"isPullRequest\":true,\"repository\":{\"nameWithOwner\":\"darlinghq/x\"}}]'";
        QTest::newRow("found-once-across-terms") << "darlinghq/x" << one << 1 << "1 existing issue(s) or PR(s) mention _Sym, a.c.";
        QTest::newRow("none") << "" << "echo '[]'" << 0 << "No existing issue or PR found for _Sym, a.c.";
        QTest::newRow("gh-fails") << "" << "echo '[]'; exit 1" << 0 << "does not mean there are none";
        QTest::newRow("not-json") << "" << "echo oops" << 0 << "does not mean there are none";
        QTest::newRow("foreign-url") << "" << "echo '[{\"number\":3,\"url\":\"file:///etc/passwd\"}]'" << 0 << "does not mean there are none";
    }
    void searches() {
        QFETCH(QString, repo); QFETCH(QString, answer); QFETCH(int, found); QFETCH(QString, summary);
        QTemporaryDir bin; QVERIFY(bin.isValid());
        const auto path = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("PATH", path); });
        QFile gh(bin.filePath("gh")); QVERIFY(gh.open(QIODevice::WriteOnly));
        gh.write(("#!/bin/sh\nprintf '%s|%s\\n' \"$*\" \"$GH_HOST$GH_REPO\" >> '" + bin.filePath("calls") + "'\n" + answer + "\n").toUtf8()); gh.close();
        QVERIFY(gh.setPermissions(QFile::ReadOwner | QFile::ExeOwner));
        qputenv("PATH", bin.path().toUtf8() + ':' + path); qputenv("GH_HOST", "evil.invalid"); const auto unset = qScopeGuard([] { qunsetenv("GH_HOST"); });
        const auto result = PrSearch::search(repo, {"_Sym", "a.c"});
        QCOMPARE(int(result.found.size()), found); if (found) QVERIFY(result.found.first().isPr); QVERIFY2(result.summary().contains(summary), qPrintable(result.summary()));
        QFile calls(bin.filePath("calls")); QVERIFY(calls.open(QIODevice::ReadOnly));
        const QByteArray first = calls.readLine().trimmed(), scope = repo.isEmpty() ? QByteArray("--owner darlinghq") : "--repo " + repo.toUtf8();
        QCOMPARE(first, "search issues --include-prs " + scope + " --limit 20 --json number,title,state,url,repository,isPullRequest -- _Sym|");
    }
    void missingCliIsAFailure() {
        const auto path = qgetenv("PATH"); const auto restore = qScopeGuard([=] { qputenv("PATH", path); }); qputenv("PATH", "/nonexistent");
        QVERIFY(!PrSearch::search({}, {"_Sym"}).error.isEmpty());
    }
};
QTEST_GUILESS_MAIN(PrSearchTest)
#include "prsearch_test.moc"
