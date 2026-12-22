// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixplan.h"
#include <QtTest>

using namespace PrefixPlan;
using Manifest::Entry;

namespace {
constexpr quint32 kFile = S_IFREG | 0644, kDir = S_IFDIR | 0755, kLink = S_IFLNK | 0777, kWhiteout = S_IFCHR;
// content is what was hashed, or a link's target.
Entry entry(const QByteArray &path, quint32 mode, const QByteArray &content = {}) {
    Entry e;
    e.path = path;
    e.mode = mode;
    (S_ISLNK(mode) ? e.target : e.sha256) = content;
    return e;
}
Result run(const Runtime &from, const Runtime &to, const QVector<Entry> &entries, const Imports &imports = {},
           bool markersReadable = true, qint64 limit = 1000) {
    Table table(from, to, imports, markersReadable, limit);
    for (const Entry &e : entries) table.add(e);
    return table.finish();
}
// "path:rule" of each item.
QStringList rows(const QVector<Item> &items) {
    QStringList out;
    for (const Item &item : items) out << QString::fromUtf8(item.path) + ':' + QString::number(int(item.rule));
    return out;
}
}

class PrefixPlanTest : public QObject {
    Q_OBJECT
private slots:
    void plan_exempts_var_tmp() {
        const Runtime to{{"var", {kLink, "private/var"}}, {"tmp", {kLink, "private/tmp"}}};
        const Result result = run({}, to, {entry("tmp", kDir), entry("var", kFile, "mine")});
        QCOMPARE(result.counts[int(Rule::VarTmp)], 2);
        QCOMPARE(rows(result.blocking) + rows(result.moves), QStringList());
    }
    void plan_import_equal_old_kept() {
        const Runtime from{{"usr/lib/a.dylib", {kFile, "old"}}}, to{{"usr/lib/a.dylib", {kFile, "new"}}};
        const Result result = run(from, to, {entry("Applications/A.app", kDir), entry("Applications/A.app/x", kFile, "u"),
                                             entry("usr/lib/a.dylib", kFile, "old")},
                                  {{"Applications/A.app"}, {"usr/lib/a.dylib"}});
        QCOMPARE(result.counts[int(Rule::Import)], 3);
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
        QCOMPARE(rows(result.kept), QStringList({"usr/lib/a.dylib:2"})); // reported: the new runtime ships it
        QVERIFY(result.kept.first().newShips);
    }
    void plan_never_moves_new_identical() {
        const Runtime both{{"f", {kFile, "x"}}, {"l", {kLink, "t"}}};
        const Result result = run(both, both, {entry("f", kFile, "x"), entry("l", kLink, "t")});
        QCOMPARE(rows(result.kept), QStringList({"f:3", "l:3"}));
        QCOMPARE(rows(result.moves), QStringList());
    }
    void plan_opaque_untouched() {
        const Runtime from{{"d/f", {kFile, "old"}}}, to{{"d", {kDir, {}}}, {"d/f", {kFile, "new"}}, {"d/g", {kFile, "n"}}};
        Entry d = entry("d", kDir);
        d.overlay.insert("opaque", "y");
        const Result result = run(from, to, {d, entry("d/f", kFile, "old"), entry("d/g", kFile, "mine"), entry("e", kFile, "u")});
        QCOMPARE(rows(result.kept), QStringList({"d/f:4", "d/g:4", "e:13"}));
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    void plan_launcher_files_not_blocking() {
        Runtime runtime;
        QVector<Entry> entries;
        for (const char *path : {"Library/Preferences/.GlobalPreferences.plist", "private/etc/group", "private/etc/master.passwd", "private/etc/passwd"}) {
            runtime.insert(path, {kFile, "shipped"});
            entries << entry(path, kFile, "written");
        }
        const Result result = run(runtime, runtime, entries);
        QCOMPARE(result.counts[int(Rule::LauncherFile)], 4);
        QCOMPARE(result.kept.size(), 4);
        QCOMPARE(rows(result.blocking), QStringList());
    }
    void plan_whiteout_blocks() {
        const Runtime runtime{{"f", {kFile, "x"}}};
        Entry marked = entry("g", kFile);
        marked.overlay.insert("whiteout", "y");
        const Result result = run(runtime, {{"f", {kFile, "x"}}, {"g", {kFile, "y"}}}, {entry("f", kWhiteout), marked, entry("h", kWhiteout)});
        QCOMPARE(rows(result.blocking), QStringList({"f:6", "g:6"}));
        QCOMPARE(rows(result.kept), QStringList({"h:13"}));
    }
    void plan_moves_empty_tree() {
        const Runtime to{{"d", {kLink, "e"}}};
        const QVector<Entry> entries{entry("d", kDir), entry("d/a", kDir), entry("d/a/b", kDir), entry("z", kDir)};
        const Result result = run({}, to, entries);
        QCOMPARE(rows(result.moves), QStringList({"d:7"}));
        QCOMPARE(result.moves.first().entries, 3);
        QCOMPARE(result.scanned, 4);
        QCOMPARE(result.keptCount, 1);
        // Without proof that no directory is opaque, none is touched.
        const Result held = run({}, to, entries, {}, false);
        QCOMPARE(rows(held.moves), QStringList());
        QCOMPARE(rows(held.blocking), QStringList({"d:7"}));
        QVERIFY(held.blocking.first().markersUnknown);
        // A tree that holds an imported app, or an opaque directory, stays.
        QCOMPARE(rows(run({}, to, entries, {{"d/a/b"}, {}}).moves), QStringList());
        QVector<Entry> opaque = entries;
        opaque[1].overlay.insert("opaque", "y");
        QCOMPARE(rows(run({}, to, opaque).blocking), QStringList({"d:8"}));
    }
    void plan_filled_dir_blocks() {
        const Runtime to{{"d", {kFile, "n"}}};
        const Result result = run({}, to, {entry("d", kDir), entry("d/a", kDir), entry("d/a/mine", kFile, "u"), entry("d/b", kDir)});
        QCOMPARE(rows(result.blocking), QStringList({"d:8"}));
        QCOMPARE(rows(result.moves), QStringList());
        QCOMPARE(rows(result.kept), QStringList({"d/a/mine:13"}));
        QCOMPARE(result.counts[int(Rule::Directory)], 2);
        QCOMPARE(result.scanned, 4);
        QCOMPARE(result.keptCount, 3);
    }
    void plan_mirrored_dir_kept() {
        const Runtime from{{"gone", {kFile, "o"}}}, to{{"d", {kDir, {}}}};
        const Result result = run(from, to, {entry("d", S_IFDIR | 0700), entry("gone", kDir), entry("mine", kDir)});
        QCOMPARE(result.counts[int(Rule::Directory)], 3);
        QCOMPARE(rows(result.moves) + rows(result.blocking) + rows(result.kept), QStringList());
    }
    void plan_moves_stale() {
        const Runtime from{{"d/f", {kFile, "old"}}, {"l", {kLink, "a"}}, {"top", {kFile, "old"}}};
        const Runtime to{{"d/f", {kFile, "new"}}, {"l", {kLink, "b"}}, {"top", {kFile, "new"}}};
        const QVector<Entry> entries{entry("d/f", kFile, "old"), entry("l", kLink, "a"), entry("top", kFile, "old")};
        QCOMPARE(rows(run(from, to, entries).moves), QStringList({"d/f:10", "l:10", "top:10"}));
        // Only below the root of the prefix can a directory hide an opaque marker.
        const Result held = run(from, to, entries, {}, false);
        QCOMPARE(rows(held.moves), QStringList({"l:10", "top:10"}));
        QCOMPARE(rows(held.blocking), QStringList({"d/f:10"}));
        QCOMPARE(held.held, 1);
    }
    void plan_entry_hides_dir_blocks() {
        const Runtime from{{"f", {kFile, "x"}}}, to{{"f", {kDir, {}}}, {"l", {kDir, {}}}};
        const Result result = run(from, to, {entry("f", kFile, "x"), entry("l", kLink, "t")});
        QCOMPARE(rows(result.blocking), QStringList({"f:11", "l:11"}));
    }
    void plan_changed_system_file_blocks() {
        const Runtime from{{"content", {kFile, "old"}}, {"dropped", {kFile, "old"}}, {"mode", {kFile, "old"}}, {"type", {kFile, "old"}}};
        const Runtime to{{"added", {kFile, "n"}}, {"content", {kFile, "new"}}, {"mode", {kFile, "new"}}, {"type", {kFile, "new"}}};
        const Result result = run(from, to, {entry("added", kFile, "u"), entry("content", kFile, "u"), entry("dropped", kFile, "u"),
                                             entry("mode", S_IFREG | 0755, "old"), entry("type", kLink, "old")});
        QCOMPARE(rows(result.blocking), QStringList({"added:12", "content:12", "dropped:12", "mode:12", "type:12"}));
        QCOMPARE(rows(result.moves), QStringList());
    }
    void plan_unknown_kept() {
        const Runtime from{{"dropped", {kFile, "old"}}};
        const Result result = run(from, {}, {entry("dropped", kFile, "old"), entry("mine", kFile), entry("sock", S_IFSOCK)});
        QCOMPARE(rows(result.kept), QStringList({"dropped:13", "mine:13", "sock:13"}));
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    // Each entry meets the condition of a later row too.
    void firstMatchingRuleWins() {
        const Runtime from{{"imp", {kFile, "old"}}, {"o/s", {kFile, "old"}}, {"same", {kFile, "x"}}, {"var", {kFile, "old"}}};
        const Runtime to{{"imp", {kFile, "old"}}, {"o/s", {kFile, "new"}}, {"same", {kFile, "x"}}, {"var", {kDir, {}}},
                         {"o/w", {kFile, "n"}}, {"private/etc/passwd", {kDir, {}}}};
        Entry o = entry("o", kDir);
        o.overlay.insert("opaque", "y");
        const Result result = run(from, to, {entry("imp", kFile, "old"), o, entry("o/s", kFile, "old"), entry("o/w", kWhiteout),
                                             entry("private/etc/passwd", kFile, "w"), entry("same", kFile, "x"), entry("var", kFile, "old")},
                                  {{}, {"imp", "var"}});
        QCOMPARE(rows(result.kept), QStringList({"imp:2", "o/s:4", "o/w:4", "private/etc/passwd:5", "same:3"}));
        QCOMPARE(result.counts[int(Rule::VarTmp)], 1);
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    void listsAreLimitedButCounted() {
        const Result result = run({}, {}, {entry("a", kFile), entry("b", kFile), entry("c", kFile)}, {}, true, 2);
        QCOMPARE(result.kept.size(), 2);
        QCOMPARE(result.keptOmitted, 1);
        QCOMPARE(result.keptCount, 3);
    }
    void onlyWhatCanBeComparedIsHashed() {
        const Runtime from{{"f", {kFile, "x"}}}, to{{"g", {kFile, "y"}}};
        QVERIFY(needsHash(entry("f", kFile), from, to));
        QVERIFY(needsHash(entry("g", kFile), from, to));
        QVERIFY(!needsHash(entry("h", kFile), from, to));
        QVERIFY(!needsHash(entry("f", S_IFREG | 0755), from, to));
        // Two files that were not hashed are not the same.
        QCOMPARE(rows(run({{"f", {kFile, {}}}}, {{"f", {kFile, {}}}}, {entry("f", kFile)}).blocking), QStringList({"f:12"}));
    }
};
QTEST_GUILESS_MAIN(PrefixPlanTest)
#include "prefixplan_test.moc"
