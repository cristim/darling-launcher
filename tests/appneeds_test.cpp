// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneeds.h"
#include "core.h"
#include <QtTest>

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
};
QTEST_GUILESS_MAIN(AppNeedsTest)
#include "appneeds_test.moc"
