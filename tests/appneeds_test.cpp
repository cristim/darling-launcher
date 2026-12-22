// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneeds.h"
#include "core.h"
#include "depscli.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>
#include <unistd.h>

using AppNeeds::Finding;

namespace {
// Lines from real runs, with the host part of the paths replaced.
const QString kHydra = "/System/Library/PrivateFrameworks/Hydra.framework/Versions/C/Hydra";
const QString kPreviewLog =
    "cache load source /System/Library/Frameworks/AVFoundation.framework/Versions/A/AVFoundation: policy=cache allow_list=hit\n"
    "dyld: Library not loaded: " + kHydra + "\n"
    "  Referenced from: /Volumes/SystemRoot/volume/System/Applications/Preview.app/Contents/MacOS/Preview\n"
    "  Reason: image not found\n"
    "abort_with_payload: reason: dyld: Using shared cache: F2E86C53-6052-388B-BA71-5A0C9B569413\n"
    "Library not loaded: " + kHydra + "\n"
    "  Referenced from: /Volumes/SystemRoot/volume/System/Applications/Preview.app/Contents/MacOS/Preview\n"
    "  Reason: image not found; code: 1\n";
const QString kSwiftAv = "/usr/lib/swift/libswiftAVFoundation.dylib";
const QString kCalculatorLog =
    "dyld: Library not loaded: " + kSwiftAv + "\n"
    "  Referenced from: /System/Library/Frameworks/SoundAnalysis.framework/Versions/A/SoundAnalysis\n"
    "  Reason: no suitable image found.  Did find:\n"
    "\t" + kSwiftAv + ": no matching architecture in universal wrapper\n"
    "\t" + kSwiftAv + ": no matching architecture in universal wrapper\n";
const QString kLangidLine = "Assertion failed: (stat(path, &stat_data) == 0), function _open_and_mmap_for_reading, file LanguageIdentifier.c, line 630.";
const QString kEmojiLine = "CoreEmoji framework bundle could not be found";

void put(const QString &path, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}
const QString kEmoji = "/System/Library/PrivateFrameworks/CoreEmoji.framework";

// A volume, a prefix holding one app, and a runtime tree.
struct Setup {
    QTemporaryDir dir;
    const QString volume = dir.path() + "/volume", prefix = dir.path() + "/prefix", tree = dir.path() + "/runtime", log = dir.path() + "/run.log";
    Setup() {
        QDir().mkpath(volume + "/Applications"); QDir().mkpath(volume + "/System/Library"); QDir().mkpath(tree + "/System/Library");
        put(prefix + "/Applications/T.app/Contents/MacOS/T");
        put(prefix + "/Applications/T.app/Contents/Info.plist",
            "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>T</string></dict></plist>");
    }
    AppNeeds::Request request() const { return {prefix, "Applications/T.app", tree, volume, log}; }
    // The report for this log text, or a report that no assertion accepts when the check itself failed.
    AppNeeds::Report run(const QString &text, AppNeeds::Request r) const {
        put(log, text.toUtf8());
        AppNeeds::Report report; QString code, error;
        if (!AppNeeds::check(r, &report, &code, &error)) report.items << AppNeeds::Item{"failed", code, {}, error, {}, {}};
        return report;
    }
    AppNeeds::Report run(const QString &text) const { return run(text, request()); }
    QString status(const QString &text) const {
        const auto report = run(text);
        return report.items.size() == 1 ? report.items[0].status : QString("%1 items").arg(report.items.size());
    }
};
QString notFound(const QString &name) { return "Library not loaded: " + name + "\n  Referenced from: /a\n  Reason: image not found\n"; }
}

class AppNeedsTest : public QObject {
    Q_OBJECT
private slots:
    void realLines() {
        const auto preview = AppNeeds::parseLog(kPreviewLog);
        QCOMPARE(preview.size(), 2);
        for (const auto &f : preview) {
            QCOMPARE(f.kind, Finding::Library); QCOMPARE(f.name, kHydra); QVERIFY(!f.wrongArch);
            QVERIFY2(f.reason.startsWith("image not found"), qPrintable(f.reason));
            QVERIFY(f.referencedFrom.endsWith("/Preview"));
        }
        const auto calculator = AppNeeds::parseLog(kCalculatorLog);
        QCOMPARE(calculator.size(), 1);
        QCOMPARE(calculator[0].name, kSwiftAv); QVERIFY(calculator[0].wrongArch);
        const auto notes = AppNeeds::parseLog(kLangidLine + "\r\n" + kEmojiLine + "\n");
        QCOMPARE(notes.size(), 2);
        QCOMPARE(notes[0].kind, Finding::Data); QCOMPARE(notes[0].name, QString("langid"));
        QCOMPARE(notes[1].kind, Finding::Framework); QCOMPARE(notes[1].name, QString("CoreEmoji"));
    }
    void otherLines() {
        QVERIFY(AppNeeds::parseLog("swaybg: /home/x/wall.png: No such file or directory\nunrelated crash\n").isEmpty());
        QVERIFY(AppNeeds::parseLog("../../etc framework bundle could not be found\na.b framework bundle could not be found\n").isEmpty());
        const auto unnamed = AppNeeds::parseLog("Library not loaded:\n");
        QCOMPARE(unnamed.size(), 1); QVERIFY(unnamed[0].name.isEmpty());
        // A reason that does not belong to this block is not taken for it.
        const auto cut = AppNeeds::parseLog("Library not loaded: /usr/lib/a.dylib\nnoise\n  Reason: image not found\n");
        QCOMPARE(cut.size(), 1); QVERIFY(cut[0].reason.isEmpty());
        const auto late = AppNeeds::parseLog("Library not loaded: /usr/lib/a.dylib\n  Referenced from: /x\nnoise\n  Reason: image not found\n");
        QCOMPARE(late.size(), 1); QCOMPARE(late[0].referencedFrom, QString("/x")); QVERIFY(late[0].reason.isEmpty());
    }
    void diagnoseKeepsItsBehaviour() {
        const auto hydra = LauncherCore::diagnose(kPreviewLog);
        QVERIFY(hydra.valid() && hydra.missingLibrary); QCOMPARE(hydra.expectedIn, kHydra);
        QVERIFY(!LauncherCore::diagnose(kCalculatorLog).valid());
        QVERIFY(!LauncherCore::diagnose("Library not loaded: /usr/lib/a b\n Referenced from: /x\n Reason: image not found\n").valid());
        const auto second = LauncherCore::diagnose("Library not loaded: @rpath/a\n Referenced from: /x\n Reason: image not found\n"
                                                   "Library not loaded: /usr/lib/b\n Referenced from: /y\n Reason: image not found\n");
        QCOMPARE(second.expectedIn, QString("/usr/lib/b")); QCOMPARE(second.referencedFrom, QString("/y"));
    }
    void libraries() {
        Setup s;
        put(s.volume + kHydra);
        auto report = s.run(kPreviewLog);
        QVERIFY(report.volumeAvailable && !report.satisfied()); QCOMPARE(report.items.size(), 1);
        QCOMPARE(report.items[0].kind, QString("library")); QCOMPARE(report.items[0].status, QString("available"));
        QCOMPARE(report.items[0].guestPath, kHydra);
        put(s.tree + kSwiftAv);
        report = s.run(kCalculatorLog);
        QCOMPARE(report.items.size(), 1); QCOMPARE(report.items[0].status, QString("wrong_arch"));
        QVERIFY(report.items[0].detail.contains("runtime problem"));
        QCOMPARE(s.status(notFound(kSwiftAv)), QString("runtime"));
        QCOMPARE(s.status(notFound("/usr/lib/libgone.dylib")), QString("not_on_volume"));
        put(s.volume + "/System/Library/dyld/dyld_shared_cache_arm64e.map", "mapping  EX  544KB\n/usr/lib/libcached.dylib\n\t__TEXT\n");
        QCOMPARE(s.status(notFound("/usr/lib/libcached.dylib")), QString("cache_only"));
        QDir().mkpath(s.volume + "/System/Library/Frameworks/Cached.framework");
        const auto unlisted = s.run(notFound("/System/Library/Frameworks/Cached.framework/Versions/A/Cached"));
        QCOMPARE(unlisted.items.value(0).status, QString("not_on_volume"));
        QVERIFY(unlisted.items.value(0).detail.contains("may be in its library cache"));
        put(s.prefix + kHydra);
        QVERIFY(s.run(kPreviewLog).satisfied()); QCOMPARE(s.status(kPreviewLog), QString("present"));
        // A later, different reason outweighs "image not found"; neither is ever offered for import.
        put(s.volume + "/usr/lib/liby.dylib");
        QCOMPARE(s.status(notFound("/usr/lib/liby.dylib") + "Library not loaded: /usr/lib/liby.dylib\n Referenced from: /a\n Reason: Incompatible library version\n"),
                 QString("load_failed"));
    }
    void frameworkResources() {
        Setup s;
        QCOMPARE(s.status(kEmojiLine), QString("not_on_volume"));
        put(s.volume + kEmoji + "/Resources/emoji.dat");
        auto report = s.run(kEmojiLine);
        QCOMPARE(report.items.size(), 1); QCOMPARE(report.items[0].kind, QString("framework-resources"));
        QCOMPARE(report.items[0].status, QString("available")); QCOMPARE(report.items[0].guestPath, kEmoji);
        put(s.prefix + kEmoji + "/Resources/emoji.dat");
        QCOMPARE(s.status(kEmojiLine), QString("present"));
        put(s.tree + kEmoji + "/Resources/emoji.dat", "the runtime's own");
        put(s.prefix + kEmoji + "/Resources/emoji.dat", "the runtime's own");
        QCOMPARE(s.status(kEmojiLine), QString("runtime"));
        QFile::remove(s.prefix + kEmoji + "/Resources/emoji.dat");
        QCOMPARE(s.status(kEmojiLine), QString("runtime"));
    }
    void languageData() {
        Setup s;
        QCOMPARE(s.status(kLangidLine), QString("not_on_volume"));
        put(s.volume + "/usr/share/langid/langid.inv");
        auto report = s.run(kLangidLine);
        QCOMPARE(report.items.size(), 1); QCOMPARE(report.items[0].kind, QString("data"));
        QCOMPARE(report.items[0].status, QString("available")); QCOMPARE(report.items[0].guestPath, QString("/usr/share/langid"));
        put(s.prefix + "/usr/share/langid/langid.inv");
        QCOMPARE(s.status(kLangidLine), QString("present"));
        put(s.tree + "/usr/share/langid/langid.inv");
        QFile::remove(s.prefix + "/usr/share/langid/langid.inv");
        QCOMPARE(s.status(kLangidLine), QString("runtime")); // with the volume: the plan leaves the runtime's files out
        auto r = s.request(); r.volume.clear();
        QCOMPARE(s.run(kLangidLine, r).items.value(0).status, QString("runtime"));
    }
    void fourFailuresAreDistinct() {
        Setup s;
        put(s.log, kPreviewLog.toUtf8());
        AppNeeds::Report report; QString code, error;
        auto r = s.request(); r.app = "Applications/Gone.app";
        QVERIFY(!AppNeeds::check(r, &report, &code, &error)); QCOMPARE(code, QString("missing-binary"));
        for (const QString &bad : {s.dir.path() + "/no.log", s.dir.path()}) {
            r = s.request(); r.log = bad;
            QVERIFY(!AppNeeds::check(r, &report, &code, &error)); QCOMPARE(code, QString("unreadable-log"));
        }
        r = s.request(); r.runtimeTree.clear();
        QVERIFY(!AppNeeds::check(r, &report, &code, &error)); QCOMPARE(code, QString("no-runtime"));
        r = s.request(); r.volume = s.dir.path() + "/unmounted";
        report = s.run(kPreviewLog + kEmojiLine + "\n" + kLangidLine, r);
        QVERIFY(!report.volumeAvailable && !report.satisfied()); QCOMPARE(report.items.size(), 3);
        for (const auto &item : report.items) QCOMPARE(item.status, QString("volume_unavailable"));
        QCOMPARE(s.status(kPreviewLog), QString("not_on_volume"));
    }
    void resourceDoubts() {
        {   // a dangling link in the prefix where the framework's resources belong
            Setup s;
            put(s.volume + kEmoji + "/Resources/emoji.dat");
            QDir().mkpath(s.prefix + kEmoji);
            QVERIFY(QFile::link(s.dir.path() + "/nowhere", s.prefix + kEmoji + "/Resources"));
            const auto report = s.run(kEmojiLine);
            QCOMPARE(report.items.value(0).status, QString("conflict")); QVERIFY(!report.satisfied());
            QVERIFY(report.items.value(0).detail.contains("CoreEmoji.framework/Resources"));
        }
        {   // the volume's side holds something that is never copied
            Setup s;
            put(s.volume + kEmoji + "/Resources/emoji.dat"); put(s.prefix + kEmoji + "/Resources/emoji.dat");
            QVERIFY(QFile::link(s.dir.path() + "/nowhere", s.volume + kEmoji + "/Resources/broken"));
            QCOMPARE(s.status(kEmojiLine), QString("conflict"));
        }
        {   // no volume: an empty folder, or any copy, is not proof
            Setup s;
            QDir().mkpath(s.prefix + "/usr/share/langid");
            auto r = s.request(); r.volume.clear();
            QCOMPARE(s.run(kLangidLine, r).items.value(0).status, QString("volume_unavailable"));
            QCOMPARE(s.status(kLangidLine), QString("not_on_volume"));
        }
        {   // one item that cannot be checked does not hide the others
            Setup s;
            put(s.volume + "/usr/share/langid/langid.inv"); put(s.volume + kEmoji + "/Resources/emoji.dat");
            QDir().mkpath(s.prefix + "/usr"); QDir().mkpath(s.dir.path() + "/elsewhere");
            QVERIFY(QFile::link(s.dir.path() + "/elsewhere", s.prefix + "/usr/share"));
            const auto report = s.run(kLangidLine + "\n" + kEmojiLine);
            QCOMPARE(report.items.size(), 2);
            QCOMPARE(report.items[0].status, QString("check_failed")); QVERIFY(!report.items[0].detail.isEmpty());
            QCOMPARE(report.items[1].status, QString("available"));
        }
    }
    void damagedCopiesOfRuntimeFiles() {
        Setup s;
        for (const char *name : {"/Resources/emoji.dat", "/Resources/other.dat"}) put(s.volume + kEmoji + name);
        put(s.prefix + kEmoji + "/Resources/other.dat"); // present, so only the damaged file is in question
        put(s.tree + kEmoji + "/Resources/emoji.dat", "intact");
        for (const char *damaged : {"", "intacx"}) {
            put(s.prefix + kEmoji + "/Resources/emoji.dat", damaged);
            const auto report = s.run(kEmojiLine);
            QCOMPARE(report.items.value(0).status, QString("conflict"));
            QVERIFY(report.items.value(0).detail.contains("Resources/emoji.dat"));
        }
        put(s.prefix + kEmoji + "/Resources/emoji.dat", "intact");
        QCOMPARE(s.status(kEmojiLine), QString("present"));
    }
    void linksCopiedFromTheRuntime() {
        Setup s;
        const QString versions = kEmoji + "/Versions";
        put(s.volume + versions + "/C/Resources/emoji.dat"); put(s.prefix + versions + "/C/Resources/emoji.dat");
        put(s.tree + versions + "/A/Resources/own.dat");
        QVERIFY(QFile::link("C", s.volume + versions + "/Current"));
        QVERIFY(QFile::link("A", s.tree + versions + "/Current"));
        QVERIFY(QFile::link("A", s.prefix + versions + "/Current"));
        QCOMPARE(s.status(kEmojiLine), QString("present"));
        QVERIFY(QFile::remove(s.prefix + versions + "/Current"));
        QVERIFY(QFile::link("B", s.prefix + versions + "/Current"));
        QCOMPARE(s.status(kEmojiLine), QString("conflict"));
    }
    void doubtsStayOutstanding() {
        for (const bool dangling : {false, true}) {   // a library behind a link in the prefix
            Setup s;
            put(s.volume + kHydra);
            if (!dangling) put(s.dir.path() + "/elsewhere" + kHydra.mid(7));
            QVERIFY(QFile::link(s.dir.path() + (dangling ? "/nowhere" : "/elsewhere"), s.prefix + "/System"));
            const auto report = s.run(kPreviewLog);
            QCOMPARE(report.items.value(0).status, QString("conflict"));
            QVERIFY2(!report.items.value(0).detail.contains(s.prefix), qPrintable(report.items.value(0).detail));
        }
        {
            Setup s;
            const auto report = s.run("Library not loaded:\n  Referenced from: /a\n  Reason: image not found\n");
            QCOMPARE(report.items.size(), 1); QCOMPARE(report.items[0].status, QString("unmapped"));
            QVERIFY(report.items[0].name.isEmpty() && !report.satisfied());
        }
    }
    void otherLetterCases() {
        Setup s;
        put(s.volume + "/System/Library/Frameworks/appkit.framework/Versions/C/AppKit");
        QCOMPARE(s.status(notFound("/System/Library/Frameworks/appkit.framework/Versions/C/AppKit")), QString("runtime"));
        put(s.tree + "/usr/lib/libz.dylib"); put(s.volume + "/usr/lib/libZ.dylib");
        QCOMPARE(s.status(notFound("/usr/lib/libZ.dylib")), QString("runtime"));
        put(s.tree + "/System/Library/Frameworks/Foo.framework/Versions/A/Foo");
        QCOMPARE(s.status(notFound("/System/Library/Frameworks/foo.framework/Versions/A/Other")), QString("runtime"));
        // A runtime folder that cannot be listed may hold the name in another case.
        if (::geteuid() == 0) QSKIP("root can list every folder");
        const QString locked = s.tree + "/usr/lib/Locked";
        QDir().mkpath(locked);
        QVERIFY(QFile::setPermissions(locked, {}));
        const QString status = s.status(notFound("/usr/lib/locked/libq.dylib"));
        QFile::setPermissions(locked, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QCOMPARE(status, QString("runtime"));
    }
    void linksOutOfTheVolume() {
        Setup s;
        put(s.dir.path() + "/outside/Resources/emoji.dat");
        QDir().mkpath(s.volume + "/System/Library/PrivateFrameworks");
        QVERIFY(QFile::link(s.dir.path() + "/outside", s.volume + kEmoji));
        QCOMPARE(s.status(kEmojiLine), QString("not_on_volume"));
        QDir().mkpath(s.volume + "/usr/share");
        QVERIFY(QFile::link(s.dir.path() + "/outside", s.volume + "/usr/share/langid"));
        QCOMPARE(s.status(kLangidLine), QString("not_on_volume"));
    }
    void hostileLines() {
        Setup s;
        put(s.dir.path() + "/secret");
        for (const QString &name : {QString("/usr/lib/../../../secret"), QString("/etc/passwd"), QString("@rpath/x.dylib"), QString("/usr/lib/a\x1b[2Jb")}) {
            const auto report = s.run(notFound(name));
            QCOMPARE(report.items.size(), 1);
            QCOMPARE(report.items[0].status, QString("unmapped")); QVERIFY(report.items[0].guestPath.isEmpty());
            const QString all = report.items[0].name + report.items[0].evidence + report.items[0].detail;
            for (const QChar c : all) QVERIFY(c.isPrint());
        }
        // A volume link that leads out of the volume is not on the volume.
        QDir().mkpath(s.volume + "/usr/lib");
        QVERIFY(QFile::link(s.dir.path() + "/secret", s.volume + "/usr/lib/libout.dylib"));
        QCOMPARE(s.status(notFound("/usr/lib/libout.dylib")), QString("not_on_volume"));
        // What the runtime has is never offered, forged or not.
        put(s.volume + "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit");
        QCOMPARE(s.status(notFound("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit")), QString("runtime"));
        put(s.volume + "/usr/lib/libz.dylib"); put(s.tree + "/usr/lib/libz.dylib");
        QCOMPARE(s.status(notFound("/usr/lib/libz.dylib")), QString("runtime"));
    }
    void caps() {
        Setup s;
        QString many;
        for (int i = 0; i <= AppNeeds::kMaxItems; ++i) many += notFound(QString("/usr/lib/lib%1.dylib").arg(i));
        auto report = s.run(many);
        QCOMPARE(report.items.size(), AppNeeds::kMaxItems); QVERIFY(report.itemsTruncated && !report.logTruncated);
        const QString padding(AppNeeds::kMaxLogBytes, ' ');
        report = s.run(padding + "\n" + kEmojiLine);
        QVERIFY(report.logTruncated); QCOMPARE(report.items.size(), 1);
        // The cut goes through "CoreEmoji": the rest of that line is not another framework.
        const QString after(AppNeeds::kMaxLogBytes - (kEmojiLine.size() - 4) - 1, ' ');
        report = s.run("x\n" + kEmojiLine + "\n" + after);
        QVERIFY(report.logTruncated && report.items.isEmpty());
        report = s.run("x\n" + kEmojiLine + "\n" + QString(AppNeeds::kMaxLogBytes - kEmojiLine.size() - 1, ' '));
        QCOMPARE(report.items.size(), 1); // a cut at a line end loses nothing
        report = s.run(kEmojiLine + "\n" + padding); // the start is cut off: finding nothing is not "satisfied"
        QVERIFY(report.logTruncated && report.items.isEmpty() && !report.satisfied());
    }
    void commandLine() {
        Setup s;
        put(s.volume + kHydra);
        put(s.log, kPreviewLog.toUtf8());
        QString out, err;
        const auto run = [&](const QStringList &args) {
            out.clear(); err.clear();
            QTextStream o(&out), e(&err);
            return depsMain(args, o, e);
        };
        const QStringList base{"check", "--prefix", s.prefix, "--app", "Applications/T.app", "--runtime-root", s.tree, "--volume", s.volume};
        QCOMPARE(run(base + QStringList{"--log", s.log, "--json"}), 3);
        auto root = QJsonDocument::fromJson(out.toUtf8()).object();
        QCOMPARE(root.value("format").toString(), QString("darling-app-needs")); QCOMPARE(root.value("version").toInt(), 1);
        QVERIFY(root.value("volume").toObject().value("available").toBool()); QCOMPARE(root.value("unchecked_relative").toInt(-1), 0);
        const auto item = root.value("items").toArray().at(0).toObject();
        QCOMPARE(item.keys(), (QStringList{"detail", "evidence", "guest_path", "kind", "name", "status"}));
        QCOMPARE(item.value("status").toString(), QString("available")); QCOMPARE(item.value("guest_path").toString(), kHydra);
        QVERIFY(root.value("recognised").toBool());
        put(s.prefix + kHydra);
        QCOMPARE(run(base + QStringList{"--log", s.log}), 0); QVERIFY2(out.startsWith("present\tlibrary\t" + kHydra), qPrintable(out));
        QCOMPARE(run(base + QStringList{"--log", s.log + ".gone", "--json"}), 1);
        root = QJsonDocument::fromJson(out.toUtf8()).object();
        QCOMPARE(root.value("error").toObject().value("code").toString(), QString("unreadable-log")); QVERIFY(!root.contains("items"));
        put(s.log, "unrelated crash\n");
        QCOMPARE(run(base + QStringList{"--log", s.log, "--json"}), 0);
        root = QJsonDocument::fromJson(out.toUtf8()).object();
        QVERIFY(root.contains("recognised") && !root.value("recognised").toBool());
        QCOMPARE(run(base + QStringList{"--log", s.log}), 0); QVERIFY(out.contains("does not mean the app works"));
        QCOMPARE(run(base), 2); // no --log
        QCOMPARE(run({"import"}), 2);
        QCOMPARE(run(base + QStringList{"--log", s.log, "--agree", "data:langid"}), 2); // check agrees to nothing
        QCOMPARE(run(base + QStringList{"--log", s.log, "--prefix", s.prefix}), 2);
        QCOMPARE(run({"--help"}), 0); QVERIFY(out.startsWith("usage: darling-launcher deps check") && out.contains("does not mean the app works"));
    }
};
QTEST_GUILESS_MAIN(AppNeedsTest)
#include "appneeds_test.moc"
