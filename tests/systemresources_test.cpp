// SPDX-License-Identifier: GPL-3.0-or-later
// Every file here is a synthetic few-byte fixture in a temporary directory, never a macOS file.
#include "systemresources.h"
#include "systemresourcescli.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <QStorageInfo>
#include <sys/stat.h>
#include <unistd.h>

using namespace SystemResources;
using FrameworkResources::applyPlan;
using FrameworkResources::Plan;
using FrameworkResources::Result;

static const QByteArray kMachO64("\xcf\xfa\xed\xfe\x0c\x00\x00\x01 stub", 12);
static bool put(const QString &path, const QByteArray &data, QFileDevice::Permissions perms = {}) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) return false;
    f.close();
    return !perms || QFile::setPermissions(path, perms);
}
static QByteArray slurp(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }
static bool link(const QString &target, const QString &path) { return QDir().mkpath(QFileInfo(path).absolutePath()) && QFile::link(target, path); }
static mode_t modeOf(const QString &path) { struct stat st; return ::stat(QFile::encodeName(path).constData(), &st) == 0 ? st.st_mode & 0777 : 0; }
static QStringList names(const QString &root) {
    QStringList all;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) { it.next(); all << QDir(root).relativeFilePath(it.filePath()); }
    all.sort();
    return all;
}

static QString bareRuntime() {
    static QTemporaryDir dir;
    QDir().mkpath(dir.path() + "/System/Library");
    return dir.path();
}

class SystemResourcesTest : public QObject {
    Q_OBJECT
    QTemporaryDir cfg;
    static constexpr const char *Bundle = "System/Library/CoreServices/SystemAppearance.bundle";
    struct Setup { QString volume, prefix, outside; };
    static Setup layout(const QTemporaryDir &t) {
        Setup s{t.path() + "/volume", t.path() + "/prefix", t.path() + "/outside"};
        QDir().mkpath(s.volume); QDir().mkpath(s.prefix); QDir().mkpath(s.outside);
        return s;
    }
    // A small bundle: data files with different modes, a nested directory, an empty file and a link that stays inside.
    static void bundle(const Setup &s) {
        const QString b = s.volume + "/" + Bundle;
        QVERIFY(put(b + "/Contents/Info.plist", "<plist>fixture</plist>", QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));
        QVERIFY(put(b + "/Contents/Resources/SystemAppearance.car", QByteArray(3000, 'c'), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther));
        QVERIFY(put(b + "/Contents/Resources/empty.dat", ""));
        QVERIFY(put(b + "/Contents/Resources/en.lproj/Strings.strings", "\"a\" = \"b\";"));
        QVERIFY(link("SystemAppearance.car", b + "/Contents/Resources/Alias.car"));
        QVERIFY(put(s.outside + "/secret", "private"));
    }
    static QList<Resource> appearance() { return {resources().first()}; } // the other built-in entries have no fixture here
    static QList<Resource> table(const QString &source = Bundle, const QString &destination = Bundle, bool required = true) {
        return {{"Fixture", source, destination, required}};
    }

private slots:
    void initTestCase() {
        QVERIFY(cfg.isValid()); qputenv("XDG_CONFIG_HOME", cfg.path().toUtf8()); // no user list file in the CLI tests
        qputenv("DARLING_INSTALL_PREFIX", bareRuntime().toUtf8());
    }
    void builtInTableIsSystemAppearanceAtTheSamePath() {
        const auto &all = resources();
        QCOMPARE(all.size(), 3);
        QCOMPARE(all[0].name, QString("SystemAppearance"));
        QCOMPARE(all[0].source, QString("System/Library/CoreServices/SystemAppearance.bundle"));
        QCOMPARE(all[0].destination, all[0].source);
        QVERIFY(all[0].required);
    }
    void coreGlyphsEntriesAreTheFrameworkPathsWithTheSkeletonLinks() {
        const QString fw = "System/Library/PrivateFrameworks/SFSymbols.framework";
        for (const char *name : {"CoreGlyphs", "CoreGlyphsPrivate"}) {
            const Resource *found = nullptr;
            for (const Resource &r : resources()) if (r.name == name) found = &r;
            QVERIFY2(found, name);
            const QString path = fw + "/Versions/A/Resources/" + name + ".bundle";
            QCOMPARE(found->source, path); QCOMPARE(found->destination, path); QVERIFY(found->required);
            QCOMPARE(found->links.size(), 2);
            QCOMPARE(found->links[0].path, fw + "/Versions/Current"); QCOMPARE(found->links[0].target, QString("A"));
            QCOMPARE(found->links[1].path, fw + "/Resources"); QCOMPARE(found->links[1].target, QString("Versions/Current/Resources"));
        }
    }
    void bothCoreGlyphsBundlesImportWithOneSetOfLinksThatResolve() {
        QTemporaryDir t; const auto s = layout(t);
        const QString fw = "System/Library/PrivateFrameworks/SFSymbols.framework/Versions/A/Resources/";
        QVERIFY(put(s.volume + "/" + fw + "CoreGlyphs.bundle/Contents/Resources/a.car", "glyphs"));
        QVERIFY(put(s.volume + "/" + fw + "CoreGlyphsPrivate.bundle/Contents/Resources/b.car", "private glyphs"));
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {"CoreGlyphs", "CoreGlyphsPrivate"}), qPrintable(error));
        QCOMPARE(plan.symlinks, 2);                                  // declared by both entries, created once
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        const QString base = s.prefix + "/System/Library/PrivateFrameworks/SFSymbols.framework";
        QCOMPARE(QFile::symLinkTarget(base + "/Versions/Current"), base + "/Versions/A");
        QCOMPARE(slurp(base + "/Resources/CoreGlyphs.bundle/Contents/Resources/a.car"), QByteArray("glyphs"));
        QCOMPARE(slurp(base + "/Resources/CoreGlyphsPrivate.bundle/Contents/Resources/b.car"), QByteArray("private glyphs"));
        Plan again;
        QVERIFY2(buildPlan(s.volume, s.prefix, &again, &error, {"CoreGlyphs", "CoreGlyphsPrivate"}), qPrintable(error));
        QVERIFY(again.entries.isEmpty() && again.conflicts.isEmpty() && again.alreadyPresent == 4); // 2 files + 2 links
    }
    void aLinkWithADifferentExistingTargetOrKindIsAConflictNeverReplaced() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QList<Resource> tbl = table(); tbl[0].links = {{"Library/F.framework/Current", "A"}, {"Library/F.framework/Resources", "Current/Resources"}};
        QVERIFY(link("B", s.prefix + "/Library/F.framework/Current"));                 // another target
        QVERIFY(put(s.prefix + "/Library/F.framework/Resources", "a regular file"));   // another kind
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl), qPrintable(error));
        QCOMPARE(plan.requiredConflicts.size(), 2);
        Result result;
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(QFile::symLinkTarget(s.prefix + "/Library/F.framework/Current"), s.prefix + "/Library/F.framework/B");
        QCOMPARE(slurp(s.prefix + "/Library/F.framework/Resources"), QByteArray("a regular file"));
    }
    void linksThatEscapeOrAreNotPlainAreRefusedAtPlanTime() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QList<Link> bad{{"Library/F.framework/L", "../outside"}, {"Library/F.framework/L", "/etc"}, {"Library/F.framework/L", ""},
                              {"Library/F.framework/L", "A/../../x"}, {"../L", "A"}, {"/Library/L", "A"}, {"L", "A"}};
        for (const Link &l : bad) {
            QList<Resource> tbl = table(); tbl[0].links = {l};
            Plan plan; QString error;
            QVERIFY2(!buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl), qPrintable(l.path + " -> " + l.target));
            QVERIFY2(error.contains("link"), qPrintable(error));
        }
        QVERIFY(QDir(s.prefix).isEmpty());
    }
    void aLinkUnderASymlinkInThePrefixIsRefused() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(link(s.outside, s.prefix + "/Library"));
        QList<Resource> tbl = table(); tbl[0].links = {{"Library/F.framework/L", "A"}};
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl));
        QVERIFY2(error.contains("symlink") && error.contains("Library"), qPrintable(error));
    }
    void guestPathsMustBeAbsoluteDeepEnoughAndUnderAnAllowedRoot() {
        QString rel, error;
        for (const char *good : {"/System/Library/CoreServices/X.bundle", "/Library/Apple/System/Library/X", "/usr/share/langid", "/private/var/db/x", "/usr/share/langid/"}) {
            QVERIFY2(parseGuestPath(good, &rel, &error), good);
            QVERIFY(!rel.startsWith('/') && !rel.endsWith('/'));
        }
        for (const char *bad : {"System/Library/X/Y", "/etc/hosts/x/y", "/Users/me/Library/x", "/System", "/System/Library", "/System/../etc/x/y", "/System/Library/../x", "/System//Library/x", "/System/./Library/x", "", "/"}) {
            QVERIFY2(!parseGuestPath(bad, &rel, &error), bad);
            QVERIFY2(!error.isEmpty(), bad);
        }
        QVERIFY(!parseGuestPath("/etc/a/b/c", &rel, &error));
        QVERIFY2(error.contains("/System") && error.contains("/Library") && error.contains("/usr") && error.contains("/private"), qPrintable(error));
    }
    void theListFileSkipsCommentsAndBlankLinesAndNamesTheBadLine() {
        QList<Resource> got; QString error;
        QVERIFY2(parseListFile("# my extras\n\n  /System/Library/CoreServices/A.bundle  \n\t\n#/System/Library/CoreServices/off.bundle\n/usr/share/thing/data\n", &got, &error), qPrintable(error));
        QCOMPARE(got.size(), 2);
        QCOMPARE(got[0].name, QString("/System/Library/CoreServices/A.bundle"));
        QCOMPARE(got[0].source, QString("System/Library/CoreServices/A.bundle"));
        QVERIFY(got[0].required && got[1].source == "usr/share/thing/data");
        QVERIFY(!parseListFile("/usr/share/ok/x\n\n/etc/x/y/z\n", &got, &error));
        QVERIFY2(error.startsWith("line 3:") && error.contains("/etc/x/y/z"), qPrintable(error));
    }
    void theListFileIsAppendedValidatedAndNotDuplicated() {
        QTemporaryDir t; const QString file = t.path() + "/cfg/list.txt";
        QList<Resource> got; QString error;
        QVERIFY2(loadListFile(file, &got, &error) && got.isEmpty(), "a missing file is an empty list");
        QVERIFY(!appendToListFile(file, "/etc/passwd/a/b", &error)); QVERIFY(!QFileInfo::exists(file));
        QVERIFY2(appendToListFile(file, "/System/Library/CoreServices/A.bundle", &error), qPrintable(error));
        QVERIFY2(appendToListFile(file, "/System/Library/CoreServices/A.bundle/", &error), qPrintable(error));
        QVERIFY2(appendToListFile(file, "/usr/share/b/c", &error), qPrintable(error));
        QCOMPARE(slurp(file), QByteArray("/System/Library/CoreServices/A.bundle\n/usr/share/b/c\n"));
        QVERIFY(put(file, "# keep\n/usr/share/x/y")); // no final newline
        QVERIFY2(appendToListFile(file, "/usr/share/z/w", &error), qPrintable(error));
        QCOMPARE(slurp(file), QByteArray("# keep\n/usr/share/x/y\n/usr/share/z/w\n"));
    }
    void cliListPrintsTheCombinedSetWithoutAVolume() {
        QTemporaryDir t; const QString file = t.path() + "/list.txt";
        QVERIFY(put(file, "# extra\n/usr/share/langid\n"));
        QString o, e; QTextStream out(&o), err(&e);
        QCOMPARE(systemResourcesImportMain({"--list", "--list-file", file, "--path", "/Library/Apple/x/y", "--link", "/Library/Apple/x/L=y"}, out, err), 0);
        const QStringList lines = o.split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 5);                                                 // 3 table entries, 1 list file path, 1 --path
        QVERIFY2(o.contains("SystemAppearance\tSystem/Library/CoreServices/SystemAppearance.bundle\trequired"), qPrintable(o));
        QVERIFY2(o.contains("CoreGlyphs\t") && o.contains("link System/Library/PrivateFrameworks/SFSymbols.framework/Versions/Current -> A"), qPrintable(o));
        QVERIFY2(o.contains("/usr/share/langid\tusr/share/langid\trequired"), qPrintable(o));
        QVERIFY2(o.contains("/Library/Apple/x/y\tLibrary/Apple/x/y\trequired\tlink Library/Apple/x/L -> y"), qPrintable(o));
        QVERIFY(e.isEmpty());
    }
    void cliPathImportsAnAdHocResourceWithItsLinkAndRefusesBadInput() {
        QTemporaryDir t; const auto s = layout(t);
        QVERIFY(put(s.volume + "/Library/Apple/Thing/Contents/data.bin", "ad hoc"));
        const QString none = t.path() + "/none.txt"; // no list file: only the table's entries are required, so narrow with --only
        auto run = [&](const QStringList &extra, QString *o, QString *e) {
            QStringList args{"--volume", s.volume, "--prefix", s.prefix, "--list-file", none}; args << extra;
            QTextStream out(o), err(e); return systemResourcesImportMain(args, out, err);
        };
        QString o, e;
        QCOMPARE(run({"--path", "/Library/Apple/Thing", "--link", "/Library/Apple/Cur=Thing", "--only", "/Library/Apple/Thing", "--yes"}, &o, &e), 0);
        QVERIFY2(o.contains("Imported 1 files"), qPrintable(o + e));
        QCOMPARE(slurp(s.prefix + "/Library/Apple/Cur/Contents/data.bin"), QByteArray("ad hoc"));
        for (const QStringList &bad : {QStringList{"--path", "relative/dir/x"}, QStringList{"--path", "/etc/a/b"}, QStringList{"--path", "/System/../etc/a/b"},
                                       QStringList{"--path", "/Library/Apple/Thing", "--link", "/Library/Apple/L=../up"}, QStringList{"--path", "/Library/Apple/Thing", "--link", "/Library/Apple/L=/abs"}}) {
            o.clear(); e.clear();
            QCOMPARE(run(QStringList(bad) << "--only" << "/Library/Apple/Thing" << "--dry-run", &o, &e), 1);
            QVERIFY2(!e.isEmpty(), qPrintable(bad.join(' ')));
        }
        o.clear(); e.clear();
        QCOMPARE(run({"--link", "/Library/Apple/L=Thing", "--dry-run"}, &o, &e), 2);
        QVERIFY2(e.contains("needs a --path"), qPrintable(e));
        o.clear(); e.clear();
        QCOMPARE(run({"--path", "/Library/Apple/Missing/x", "--only", "/Library/Apple/Missing/x", "--dry-run"}, &o, &e), 1);
        QVERIFY2(e.contains("Library/Apple/Missing/x"), qPrintable(e));
    }
    void cliListRejectsBadArgsAndInvalidLinks() {
        QTemporaryDir t; const QString badFile = t.path() + "/bad.txt";
        QVERIFY(put(badFile, "/Library/Apple/ok/x\n/etc/nope/y/z\n"));
        auto run = [](const QStringList &args, QString *o, QString *e) {
            QTextStream out(o), err(e); return systemResourcesImportMain(args, out, err);
        };
        for (const QStringList &bad2 : {QStringList{"--list", "--unknown"}, QStringList{"--list", "--only", "SystemAppearance"},
                                        QStringList{"--list", "--list"}, QStringList{"--list", "--list-file", badFile, "--list-file", badFile},
                                        QStringList{"--list", "--path"}, QStringList{"--list", "--help"}}) {
            QString o, e;
            QCOMPARE(run(bad2, &o, &e), 2);
            QVERIFY2(!e.isEmpty(), qPrintable(bad2.join(' ')));
        }
        for (const QStringList &bad1 : {QStringList{"--list", "--path", "/Library/Apple/x/y", "--link", "/Library/Apple/x/L=../escape"},
                                        QStringList{"--list", "--path", "/Library/Apple/x/y", "--link", "/Library/Apple/x/L="},
                                        QStringList{"--list", "--path", "/Library/Apple/x/y", "--link", "/Library/Apple/x/L=A", "--link", "/Library/Apple/x/L=B"},
                                        QStringList{"--list", "--list-file", badFile}}) {
            QString o, e;
            QCOMPARE(run(bad1, &o, &e), 1);
            QVERIFY2(!e.isEmpty(), qPrintable(bad1.join(' ')));
        }
    }
    void cliErrorsOnMissingValuesBadListFileAndMissingLinkEquals() {
        QTemporaryDir t; const auto s = layout(t);
        const QString badFile = t.path() + "/bad.txt", none = t.path() + "/none.txt";
        QVERIFY(put(badFile, "/Library/Apple/ok/x\n/etc/nope/y/z\n"));
        QVERIFY(put(s.volume + "/Library/Apple/Thing/data.bin", "x"));
        auto run = [&](const QStringList &extra, QString *o, QString *e) {
            QStringList args{"--volume", s.volume, "--prefix", s.prefix}; args << extra;
            QTextStream out(o), err(e); return systemResourcesImportMain(args, out, err);
        };
        for (const char *opt : {"--path", "--link", "--list-file"}) {
            QString o, e;
            QCOMPARE(run({"--list-file", none, "--dry-run", opt}, &o, &e), 2);
            QVERIFY2(e.contains("usage:"), qPrintable(e));
        }
        QString o, e;
        QCOMPARE(run({"--list-file", none, "--path", "/Library/Apple/Thing", "--link", "/Library/Apple/L", "--dry-run"}, &o, &e), 2);
        QVERIFY2(e.contains("="), qPrintable(e));
        o.clear(); e.clear();
        QCOMPARE(run({"--list-file", none, "--path", "/Library/Apple/Thing", "--link", "/Library/Apple/L=", "--dry-run"}, &o, &e), 1);
        QVERIFY2(e.contains("link"), qPrintable(e));
        o.clear(); e.clear();
        QCOMPARE(run({"--list-file", badFile, "--dry-run"}, &o, &e), 1);
        QVERIFY2(e.contains("line 2:"), qPrintable(e));
    }
    void conflictingLinksAndPathLinkCollisionsFailAtPlanTime() {
        QTemporaryDir t; const auto s = layout(t);
        QVERIFY(put(s.volume + "/Library/Apple/Thing/Sub/data.bin", "d"));
        QVERIFY(put(s.volume + "/Library/Apple/File", "f"));
        {
            QList<Resource> tbl{{"One", "Library/Apple/Thing", "Library/Apple/Thing", true, {{"Library/Apple/L", "A"}}},
                                {"Two", "Library/Apple/File", "Library/Apple/File", true, {{"Library/Apple/L", "B"}}}};
            Plan plan; QString error;
            QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl));
            QVERIFY2(error.contains("conflicting"), qPrintable(error));
        }
        {
            const QString none = t.path() + "/none.txt";
            QString o, e; QTextStream out(&o), err(&e);
            QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--list-file", none,
                "--path", "/Library/Apple/Thing", "--link", "/Library/Apple/Thing=Other", "--only", "/Library/Apple/Thing", "--dry-run"}, out, err), 1);
            QVERIFY2(e.contains("collides"), qPrintable(e));
        }
        {
            QList<Resource> tbl{{"DirChild", "Library/Apple/Thing/Sub", "Library/Apple/Thing/Sub", true, {{"Library/Apple/Thing", "Other"}}}};
            Plan plan; QString error;
            QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl));
            QVERIFY2(error.contains("collides"), qPrintable(error));
        }
        {
            QList<Resource> tbl{{"FileParent", "Library/Apple/File", "Library/Apple/File", true, {{"Library/Apple/File/Sub", "Other"}}}};
            Plan plan; QString error;
            QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, tbl));
            QVERIFY2(error.contains("cannot sit beneath"), qPrintable(error));
        }
        QVERIFY(QDir(s.prefix).isEmpty());
    }
    void multiplePathsDuplicatesAndTrailingSlashOnly() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(put(s.volume + "/Library/Apple/One/a.bin", "one"));
        QVERIFY(put(s.volume + "/Library/Apple/Two/b.bin", "two"));
        const QString listFile = t.path() + "/list.txt";
        QVERIFY(put(listFile, "/System/Library/CoreServices/SystemAppearance.bundle\n/Library/Apple/One\n/Library/Apple/One/\n"));
        {
            QString o, e; QTextStream out(&o), err(&e);
            QCOMPARE(systemResourcesImportMain({"--list", "--list-file", listFile, "--path", "/Library/Apple/One",
                "--path", "/Library/Apple/Two", "--path", "/System/Library/CoreServices/SystemAppearance.bundle",
                "--link", "/Library/Apple/Cur=One"}, out, err), 0);
            const QStringList lines = o.split('\n', Qt::SkipEmptyParts);
            QCOMPARE(lines.size(), 5); // 3 built-ins + One + Two (no duplicates)
            QVERIFY2(o.contains("/Library/Apple/One\tLibrary/Apple/One\trequired\tlink Library/Apple/Cur -> One"), qPrintable(o));
            QVERIFY2(!o.contains("/Library/Apple/Two\tLibrary/Apple/Two\trequired\tlink"), qPrintable(o));
        }
        {
            QString o, e; QTextStream out(&o), err(&e);
            // --link attached to the first --path (/Library/Apple/One) is skipped when --only selects Two; trailing '/' in --only is stripped
            QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--list-file", listFile,
                "--path", "/Library/Apple/One", "--path", "/Library/Apple/Two", "--link", "/Library/Apple/Cur=One",
                "--only", "/Library/Apple/Two/", "--yes"}, out, err), 0);
            QVERIFY2(o.contains("Imported 1 files"), qPrintable(o + e));
            QVERIFY(!QFileInfo::exists(s.prefix + "/Library/Apple/Cur") && !QFileInfo(s.prefix + "/Library/Apple/Cur").isSymLink());
        }
        {
            QString o, e; QTextStream out(&o), err(&e);
            // Built-in SystemAppearance matched by full path in --only, without double-counting the duplicate list-file entry
            QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--list-file", listFile,
                "--only", "/System/Library/CoreServices/SystemAppearance.bundle/", "--dry-run"}, out, err), 0);
            QVERIFY2(o.contains("To copy: 4 files"), qPrintable(o));
        }
    }
    void copiesTheTreeKeepingSymlinksAndModes() {
        QTemporaryDir t; QVERIFY(t.isValid()); const auto s = layout(t); bundle(s);
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), "built-in table finds the fixture");
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        const QString d = s.prefix + "/" + Bundle;
        QCOMPARE(slurp(d + "/Contents/Info.plist"), QByteArray("<plist>fixture</plist>"));
        QCOMPARE(slurp(d + "/Contents/Resources/SystemAppearance.car"), QByteArray(3000, 'c'));
        QVERIFY(QFileInfo(d + "/Contents/Resources/empty.dat").isFile());
        QCOMPARE(slurp(d + "/Contents/Resources/en.lproj/Strings.strings"), QByteArray("\"a\" = \"b\";"));
        QVERIFY(QFileInfo(d + "/Contents/Resources/Alias.car").isSymLink());
        QCOMPARE(QFile::symLinkTarget(d + "/Contents/Resources/Alias.car"), d + "/Contents/Resources/SystemAppearance.car");
        QCOMPARE(int(modeOf(d + "/Contents/Resources/SystemAppearance.car")), 0644); // source 0755: the execute bits are dropped
        QCOMPARE(int(modeOf(d + "/Contents/Info.plist")), 0644);
        QCOMPARE(result.files, 4); QCOMPARE(result.symlinks, 1);
        QCOMPARE(names(s.prefix).filter("secret").size(), 0);
    }
    void modeIsTheSourceModeWithoutExecuteSetuidStickyAndGroupOtherWrite() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString b = s.volume + "/" + Bundle + "/Contents/";
        QVERIFY(put(b + "suid", "x")); QVERIFY(::chmod(QFile::encodeName(b + "suid").constData(), 04755) == 0);
        QVERIFY(put(b + "sticky", "x")); QVERIFY(::chmod(QFile::encodeName(b + "sticky").constData(), 01777) == 0);
        QVERIFY(put(b + "private", "x")); QVERIFY(::chmod(QFile::encodeName(b + "private").constData(), 0600) == 0);
        QVERIFY(put(b + "groupw", "x")); QVERIFY(::chmod(QFile::encodeName(b + "groupw").constData(), 0664) == 0);
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        const QString d = s.prefix + "/" + Bundle + "/Contents/";
        struct stat st;
        for (const char *name : {"suid", "sticky"}) {
            QVERIFY(::stat(QFile::encodeName(d + name).constData(), &st) == 0);
            QVERIFY2((st.st_mode & 07000) == 0, name);
        }
        QCOMPARE(int(modeOf(d + "suid")), 0644);   // 04755 & 0644
        QCOMPARE(int(modeOf(d + "sticky")), 0644);   // 01777 & 0644
        QCOMPARE(int(modeOf(d + "private")), 0600);
        QCOMPARE(int(modeOf(d + "groupw")), 0644);   // 0664 & 0644
    }
    void dryRunWritesNothingAndSourceIsUntouched() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QStringList before = names(s.volume);
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QVERIFY(plan.files == 4 && plan.symlinks == 1 && plan.bytes > 3000);
        QVERIFY(QDir(s.prefix).isEmpty());
        QCOMPARE(names(s.volume), before);
    }
    void requiredMissingSourceNamesThePath() {
        QTemporaryDir t; const auto s = layout(t);
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains(Bundle) && error.contains("SystemAppearance") && error.contains("Nothing was imported"), qPrintable(error));
        QVERIFY(QDir(s.prefix).isEmpty());
    }
    void optionalMissingSourceIsReportedAndSkipped() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QList<Resource> two = table(); two.append({"Extra", "System/Library/Nope.bundle", "System/Library/Nope.bundle", false});
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, two), qPrintable(error));
        QVERIFY(plan.files == 4);
        QVERIFY2(plan.refused.size() == 1 && plan.refused[0].contains("System/Library/Nope.bundle") && plan.refused[0].contains("optional"), qPrintable(plan.refused.join("|")));
    }
    void destinationOutsideThePrefixIsRefused() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        for (const QString &bad : {QString("../escape"), QString("System/../../escape"), QString("/abs/path"), QString(""), QString("a//b"), QString("./x")}) {
            Plan plan; QString error;
            QVERIFY2(!buildPlan(s.volume, s.prefix, &plan, &error, {}, table(Bundle, bad)), qPrintable(bad));
            QVERIFY2(error.contains("destination") && error.contains("inside the prefix"), qPrintable(error));
        }
        QVERIFY(QDir(s.prefix).isEmpty()); QVERIFY(!QFileInfo::exists(t.path() + "/escape"));
    }
    void sourceOutsideTheVolumeIsRefused() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, table("../outside", "x")));
        QVERIFY2(error.contains("source path"), qPrintable(error));
    }
    void aSymlinkInThePrefixDestinationIsNotFollowed() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(link(s.outside, s.prefix + "/System"));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("symlink") && error.contains("System"), qPrintable(error));
        QVERIFY(QDir(s.outside).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size() == 1);
    }
    void symlinksLeavingTheSourceTreeAreRefused() {
        for (const QString &text : {QString("../../../../../../../outside/secret"), QString("/etc/hostname"), QString("missing-target"), QString("../../../../../../../outside")}) {
            QTemporaryDir t; const auto s = layout(t); bundle(s);
            QVERIFY(link(text, s.volume + "/" + Bundle + "/Contents/Resources/bad"));
            Plan plan; QString error;
            QVERIFY2(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(text));
            QVERIFY2(error.contains("bad") && error.contains("nothing was imported"), qPrintable(error));
            QVERIFY(QDir(s.prefix).isEmpty());
        }
    }
    void anOptionalResourceWithARefusedLinkIsPartlyImportedAndListed() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(link("../../../../../../../outside/secret", s.volume + "/" + Bundle + "/Contents/Resources/bad"));
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, table(Bundle, Bundle, false)), qPrintable(error));
        QVERIFY(plan.refused.size() == 1 && plan.refused[0].contains("leaves the resource"));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QVERIFY(!QFileInfo(s.prefix + "/" + Bundle + "/Contents/Resources/bad").isSymLink());
        QVERIFY(QFileInfo(s.prefix + "/" + Bundle + "/Contents/Info.plist").isFile());
    }
    void aSymlinkAtTheSourceRootOrItsParentIsRefused() {
        QTemporaryDir t; const auto s = layout(t);
        QVERIFY(put(s.outside + "/x.bundle/data", "outside"));
        QVERIFY(link(s.outside + "/x.bundle", s.volume + "/" + Bundle));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("symlink") && error.contains("SystemAppearance.bundle"), qPrintable(error));
        QVERIFY(QDir(s.prefix).isEmpty());
    }
    void anExistingIdenticalFileIsSkippedAndADifferentOneIsLeftAlone() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString d = s.prefix + "/" + Bundle;
        QVERIFY(put(d + "/Contents/Info.plist", "<plist>fixture</plist>"));                  // identical
        QVERIFY(put(d + "/Contents/Resources/SystemAppearance.car", "darling's own copy")); // different
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QCOMPARE(plan.alreadyPresent, 1);
        QCOMPARE(plan.conflicts, QStringList{QString(Bundle) + "/Contents/Resources/SystemAppearance.car"});
        QCOMPARE(plan.requiredConflicts, plan.conflicts); // the entry is required, so a caller must fail on it
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(slurp(d + "/Contents/Resources/SystemAppearance.car"), QByteArray("darling's own copy"));
        QCOMPARE(slurp(d + "/Contents/Resources/en.lproj/Strings.strings"), QByteArray("\"a\" = \"b\";"));
        Plan again;
        QVERIFY2(buildPlan(s.volume, s.prefix, &again, &error, {}, appearance()), qPrintable(error));
        QVERIFY(again.entries.isEmpty());
        QCOMPARE(again.conflicts.size(), 1);
    }
    void aSecondRunHasNothingLeftToCopy() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        Plan again;
        QVERIFY2(buildPlan(s.volume, s.prefix, &again, &error, {}, appearance()), qPrintable(error));
        QVERIFY(again.entries.isEmpty() && again.conflicts.isEmpty() && again.alreadyPresent == 5);
    }
    void aDifferentDestinationReceivesTheSourceBytes() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, table(Bundle, "Library/Elsewhere.bundle")), qPrintable(error));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(slurp(s.prefix + "/Library/Elsewhere.bundle/Contents/Resources/SystemAppearance.car"), QByteArray(3000, 'c'));
        QVERIFY(!QFileInfo::exists(s.prefix + "/" + Bundle));
    }
    void aSingleFileResourceIsCopied() {
        QTemporaryDir t; const auto s = layout(t);
        QVERIFY(put(s.volume + "/usr/share/thing.dat", "one file"));
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, table("usr/share/thing.dat", "usr/share/thing.dat")), qPrintable(error));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(slurp(s.prefix + "/usr/share/thing.dat"), QByteArray("one file"));
    }
    void executableCodeIsRefusedNotCopied() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(put(s.volume + "/" + Bundle + "/Contents/Resources/tool", kMachO64));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("tool") && error.contains("executable code"), qPrintable(error));
    }
    void onlyNarrowsTheTableAndAnUnknownNameFails() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QList<Resource> two = table(); two.append({"Second", "usr/share/missing", "usr/share/missing", true});
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {"Fixture"}, two), qPrintable(error)); // the missing required one is not asked for
        QVERIFY(plan.files == 4);
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {"Nope"}, two));
        QVERIFY2(error.contains("Nope"), qPrintable(error));
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, two));
        QVERIFY2(error.contains("usr/share/missing"), qPrintable(error));
    }
    void aDifferentFileOfAnOptionalEntryIsOnlyAWarning() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(put(s.prefix + "/" + Bundle + "/Contents/Info.plist", "different"));
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, table(Bundle, Bundle, false)), qPrintable(error));
        QCOMPARE(plan.conflicts.size(), 1); QVERIFY(plan.requiredConflicts.isEmpty());
    }
    void aLinkConflictOfASecondResourceSharingTheDestinationIsNotRequired() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString parent = "System/Library/CoreServices";
        QVERIFY(QDir().mkpath(s.prefix + "/" + parent));
        QVERIFY(QFile::link("other", s.prefix + "/" + parent + "/L"));
        const QList<Resource> two{{"a", Bundle, Bundle, true}, {"b", Bundle, Bundle, false, {{parent + "/L", "SystemAppearance.bundle"}}}};
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, two), qPrintable(error));
        QVERIFY2(plan.conflicts.contains(parent + "/L"), qPrintable(plan.conflicts.join(",")));
        QVERIFY2(plan.requiredConflicts.isEmpty(), qPrintable(plan.requiredConflicts.join(",")));
    }
    void sameSizeDifferentContentOrALongerFileIsAConflict() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString car = s.prefix + "/" + Bundle + "/Contents/Resources/SystemAppearance.car";
        for (const QByteArray &other : {QByteArray(3000, 'x'), QByteArray(3000, 'c') + "extra", QByteArray(2999, 'c')}) {
            QVERIFY(put(car, other));
            Plan plan; QString error;
            QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
            QVERIFY2(plan.conflicts.contains(QString(Bundle) + "/Contents/Resources/SystemAppearance.car"), qPrintable(QString::number(other.size())));
            QCOMPARE(plan.alreadyPresent, 0);
        }
    }
    void symlinksInThePrefixAreConflictsAndNeverFollowed() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString d = s.prefix + "/" + Bundle;
        QVERIFY(put(s.outside + "/leaf", "<plist>fixture</plist>")); // same bytes as the source, so only the link itself can make it a conflict
        QVERIFY(link(s.outside + "/leaf", d + "/Contents/Info.plist"));            // a file leaf that is a link
        QVERIFY(link(s.outside, d + "/Contents/Resources/en.lproj"));              // a subdirectory that is a link
        Plan plan; Result result; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QVERIFY(plan.conflicts.contains(QString(Bundle) + "/Contents/Info.plist"));
        QVERIFY(plan.conflicts.contains(QString(Bundle) + "/Contents/Resources/en.lproj"));
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(slurp(s.outside + "/leaf"), QByteArray("<plist>fixture</plist>"));
        QCOMPARE(plan.alreadyPresent, 0);
        QCOMPARE(names(s.outside), (QStringList{"leaf", "secret"}));
    }
    void existingSymlinksAtTheDestinationAreComparedByTheirText() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString alias = s.prefix + "/" + Bundle + "/Contents/Resources/Alias.car";
        QVERIFY(link("SystemAppearance.car", alias));                               // identical
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QCOMPARE(plan.alreadyPresent, 1); QVERIFY(plan.conflicts.isEmpty());
        QVERIFY(QFile::remove(alias)); QVERIFY(link("elsewhere", alias));           // different text
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QCOMPARE(plan.alreadyPresent, 0);
        QCOMPARE(plan.conflicts, QStringList{QString(Bundle) + "/Contents/Resources/Alias.car"});
        Result result;
        QVERIFY2(applyPlan(s.volume, s.prefix, bareRuntime(), plan, &result, &error), qPrintable(error));
        QCOMPARE(QFile::symLinkTarget(alias), s.prefix + "/" + Bundle + "/Contents/Resources/elsewhere");
    }
    void aSpecialFileInTheSourceIsRefused() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString fifo = s.volume + "/" + Bundle + "/Contents/Resources/pipe";
        QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("Resources/pipe") && error.contains("not a regular file"), qPrintable(error));
    }
    void anAbsoluteSymlinkIsRefusedEvenIfItPointsInsideTheSource() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(link(s.volume + "/" + Bundle + "/Contents/Info.plist", s.volume + "/" + Bundle + "/Contents/abs"));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("Contents/abs") && error.contains("absolute"), qPrintable(error));
    }
    void tooDeepANestingFailsWithThePath() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QString deep = s.volume + "/" + Bundle + "/Contents";
        for (int i = 0; i < 40; ++i) deep += "/d";
        QVERIFY(put(deep + "/f", "x"));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("too deep"), qPrintable(error));
    }
    void anUnreadableSourceDirectoryFailsTheWholePlan() {
        if (::geteuid() == 0) QSKIP("running as root: chmod 000 does not stop root from reading the directory");
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString locked = s.volume + "/" + Bundle + "/Contents/Resources/en.lproj";
        QVERIFY(QFile::setPermissions(locked, QFile::Permissions()));
        Plan plan; QString error;
        const bool ok = buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance());
        QFile::setPermissions(locked, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); // let the temporary directory be removed
        QVERIFY2(!ok, "a directory that cannot be read must fail the plan, not shrink it");
        QVERIFY2(error.contains("en.lproj") && error.contains("Cannot read"), qPrintable(error));
        QVERIFY(QDir(s.prefix).isEmpty());
    }
    void aDestinationParentThatIsAFileIsRefusedAtPlanTime() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        QVERIFY(put(s.prefix + "/System/Library", "i am a file"));
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()));
        QVERIFY2(error.contains("not a directory") && error.contains("System/Library"), qPrintable(error));
    }
    void thePlanReportsTheFreeSpaceOfThePrefix() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error));
        QVERIFY(plan.availableBytes > 0);
        QVERIFY(qAbs(plan.availableBytes - QStorageInfo(s.prefix).bytesAvailable()) < (64ll << 20));
        QCOMPARE(plan.enoughSpace(), qint64(plan.bytes) + Plan::kReserveBytes <= plan.availableBytes);
    }
    void cliFailsOnAnExistingDifferentRequiredFile() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString car = s.prefix + "/" + Bundle + "/Contents/Resources/SystemAppearance.car";
        QVERIFY(put(car, "darling's own"));
        for (const QStringList &extra : {QStringList{"--dry-run"}, QStringList{"--yes"}}) {
            QStringList args{"--volume", s.volume, "--prefix", s.prefix}; args << extra;
            if (!extra.contains("--only")) args << "--only" << "SystemAppearance";
            QString o, e; QTextStream out(&o), err(&e);
            QCOMPARE(systemResourcesImportMain(args, out, err), 1);
            QVERIFY2(e.contains("Conflict: " + QString(Bundle) + "/Contents/Resources/SystemAppearance.car exists and differs; not replaced"), qPrintable(e));
            QVERIFY(!o.contains("Already present: nothing"));
        }
        QCOMPARE(slurp(car), QByteArray("darling's own"));
        // every other file was still added, and with nothing left to add the answer stays a failure
        QCOMPARE(slurp(s.prefix + "/" + Bundle + "/Contents/Info.plist"), QByteArray("<plist>fixture</plist>"));
        QString o, e; QTextStream out(&o), err(&e);
        QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--yes", "--only", "SystemAppearance"}, out, err), 1);
        QVERIFY2(!o.contains("Already present: nothing"), qPrintable(o));
    }
    void anUnknownOnlyNameListsTheValidOnes() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        Plan plan; QString error;
        QVERIFY(!buildPlan(s.volume, s.prefix, &plan, &error, {"Nope"}, resources()));
        QVERIFY2(error.contains("Nope") && error.contains("Valid names: SystemAppearance"), qPrintable(error));
    }
    void aWrongKindAtARequiredDestinationIsAConflictAndTheCliFails() {
        struct Case { const char *what; const char *rel; bool dir; } cases[] = {
            {"a directory where a file is expected", "/Contents/Info.plist", true},
            {"a file where a directory is expected", "/Contents/Resources/en.lproj", false},
            {"a regular file where a symlink is expected", "/Contents/Resources/Alias.car", false},
        };
        for (const Case &c : cases) {
            QTemporaryDir t; const auto s = layout(t); bundle(s);
            const QString path = s.prefix + "/" + Bundle + c.rel, rel = QString(Bundle) + c.rel;
            if (c.dir) QVERIFY(QDir().mkpath(path)); else QVERIFY(put(path, "not what the source has"));
            Plan plan; QString error;
            QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), c.what);
            QVERIFY2(plan.conflicts.contains(rel) && plan.requiredConflicts.contains(rel), c.what);
            QCOMPARE(plan.alreadyPresent, 0);
            QString o, e; QTextStream out(&o), err(&e);
            QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--yes", "--only", "SystemAppearance"}, out, err), 1);
            QVERIFY2(e.contains("Conflict: " + rel), c.what);
            QVERIFY2(QFileInfo(path).isDir() == c.dir, c.what); // left as it was
        }
    }
    void aFifoAtAFileDestinationIsAConflictWithoutBlocking() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        const QString path = s.prefix + "/" + Bundle + "/Contents/Resources/empty.dat"; // the source is empty too: sizes match
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QVERIFY(::mkfifo(QFile::encodeName(path).constData(), 0600) == 0);
        Plan plan; QString error;
        QVERIFY2(buildPlan(s.volume, s.prefix, &plan, &error, {}, appearance()), qPrintable(error)); // opening the FIFO would hang here
        QVERIFY(plan.conflicts.contains(QString(Bundle) + "/Contents/Resources/empty.dat"));
    }
    void cliDryRunNeedsYesThenImports() {
        QTemporaryDir t; const auto s = layout(t); bundle(s);
        auto run = [&](const QStringList &extra, QString *o, QString *e) {
            QStringList args{"--volume", s.volume, "--prefix", s.prefix}; args << extra;
            if (!extra.contains("--only")) args << "--only" << "SystemAppearance";
            QTextStream out(o), err(e);
            return systemResourcesImportMain(args, out, err);
        };
        QString o, e;
        QCOMPARE(run({"--dry-run"}, &o, &e), 0);
        QVERIFY2(o.contains("To copy: 4 files") && o.contains("Dry run"), qPrintable(o));
        QVERIFY(QDir(s.prefix).isEmpty());
        o.clear(); e.clear();
        QCOMPARE(run({}, &o, &e), 2);                       // plan printed, nothing copied without --yes
        QVERIFY(e.contains("--yes") && QDir(s.prefix).isEmpty());
        o.clear(); e.clear();
        QCOMPARE(run({"--yes", "--only", "SystemAppearance"}, &o, &e), 0);
        QVERIFY2(o.contains("Imported 4 files"), qPrintable(o + e));
        QCOMPARE(slurp(s.prefix + "/" + Bundle + "/Contents/Resources/SystemAppearance.car"), QByteArray(3000, 'c'));
        o.clear(); e.clear();
        QCOMPARE(run({"--yes"}, &o, &e), 0);
        QVERIFY2(o.contains("Already present"), qPrintable(o));
        o.clear(); e.clear();
        QCOMPARE(run({"--yes", "--only", "Nope"}, &o, &e), 1);
        QVERIFY2(e.contains("Nope"), qPrintable(e));
    }
    void cliFailsWithTheRequiredPathAndRejectsBadUsage() {
        QTemporaryDir t; const auto s = layout(t);
        QString o, e;
        { QTextStream out(&o), err(&e); QCOMPARE(systemResourcesImportMain({"--volume", s.volume, "--prefix", s.prefix, "--yes", "--only", "SystemAppearance"}, out, err), 1); }
        QVERIFY2(e.contains(Bundle), qPrintable(e));
        e.clear();
        { QTextStream out(&o), err(&e); QCOMPARE(systemResourcesImportMain({"--volume", s.volume}, out, err), 2); }
        QVERIFY(e.contains("usage: darling-launcher system-resources-import"));
    }
};

QTEST_APPLESS_MAIN(SystemResourcesTest)
#include "systemresources_test.moc"
