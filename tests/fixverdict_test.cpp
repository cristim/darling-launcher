// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverdict.h"
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
using namespace FixVerdict;
Q_DECLARE_METATYPE(FixVerdict::Run)
Q_DECLARE_METATYPE(FixVerdict::Kind)

namespace {
const QString kOriginal = "/usr/lib/libExample.dylib";
const MissingSymbol kReported{"_Example", "/Applications/Test.app/Contents/MacOS/Test", kOriginal};
QString missing(const QString &symbol, const QString &image) {
    return "dyld: Symbol not found: " + symbol + "\n  Referenced from: /Applications/Test.app/Contents/MacOS/Test\n  Expected in: " + image + "\n";
}
QString loaded(const QString &image) { return "dyld[42]: <01234567-89AB-CDEF-0123-456789ABCDEF> " + image + "\n"; }
QString guest(const QString &hostPath) { return "/Volumes/SystemRoot" + hostPath; }
Result as(Kind kind) { return {kind, "detail"}; }
}

class FixVerdictTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QString library; // the replacing library; the framework-like link next to it leads to it
private slots:
    void initTestCase() {
        const QString root = QFileInfo(dir.path()).canonicalFilePath();
        QVERIFY(QDir(root).mkpath("override") && QDir(root).mkpath("link"));
        library = root + "/override/libExample.dylib";
        QFile file(library);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(QFile::link(library, root + "/link/libExample.dylib"));
    }
    void judgesOneRun_data() {
        QTest::addColumn<Run>("run"); QTest::addColumn<bool>("replaced"); QTest::addColumn<Kind>("kind"); QTest::addColumn<QString>("detail");
        const QString same = missing("_Example", kOriginal), ours = loaded(guest(library)), root = QFileInfo(library).path();
        const auto row = [](const char *name, const Run &run, bool replaced, Kind kind, const QString &detail) { QTest::newRow(name) << run << replaced << kind << detail; };
        row("same failure, exit code", {1, false, false, false, same}, false, Kind::FailedAsReported, "_Example");
        row("same failure, signal", {6, true, false, false, same}, false, Kind::FailedAsReported, "_Example");
        row("same failure, original named", {1, false, false, false, ours + same}, true, Kind::FailedAsReported, "_Example");
        row("same failure, replaced file named", {1, false, false, false, ours + missing("_Example", guest(library))}, true, Kind::FailedAsReported, "_Example");
        row("replaced file named without a replacement", {1, false, false, false, missing("_Example", guest(library))}, false, Kind::Other, "Symbol not found");
        row("another symbol", {1, false, false, false, ours + missing("_Next", kOriginal)}, true, Kind::Other, "_Next");
        row("another image", {1, false, false, false, missing("_Example", "/usr/lib/libOther.dylib")}, false, Kind::Other, "_Example");
        row("failure text, exit 0", {0, false, false, false, same}, false, Kind::Other, "_Example");
        row("failure text, still running", {0, false, true, false, ours + same}, true, Kind::Other, "_Example");
        row("library not loaded", {0, false, false, false, ours + "dyld: Library not loaded: /usr/lib/x.dylib\n"}, true, Kind::Other, "Library not loaded");
        row("uncaught exception", {0, false, true, false, ours + "*** Terminating app due to uncaught exception 'A', reason: 'b'\n"}, true, Kind::Other, "uncaught exception");
        row("unrecognized selector", {0, false, true, false, ours + "-[A b]: unrecognized selector sent to instance 0x1\n"}, true, Kind::Other, "unrecognized selector");
        row("crash report", {0, false, true, false, ours + "=== darling crash report v1 ===\nsignal: SIGSEGV (11) si_code 1\n"}, true, Kind::Other, "SIGSEGV");
        row("silent exit code", {3, false, false, false, ours}, true, Kind::Other, "exit code 3");
        row("silent signal", {11, true, false, false, ours}, true, Kind::Other, "signal 11");
        row("exits normally", {0, false, false, false, ours}, true, Kind::Works, "exited normally");
        row("still running", {0, false, true, false, ours}, true, Kind::Works, "still running");
        row("older line format", {0, false, false, false, "dyld: loaded: <01234567-89AB-CDEF-0123-456789ABCDEF> " + guest(library) + "\n"}, true, Kind::Works, "exited normally");
        row("loaded through a link", {0, false, false, false, loaded(guest(QDir::cleanPath(root + "/../link/libExample.dylib")))}, true, Kind::Works, "exited normally");
        row("no loaded lines", {0, false, false, false, "hello\n"}, true, Kind::Invalid, "not reported as loaded");
        row("path only mentioned", {0, false, false, false, "using " + guest(library) + "\n"}, true, Kind::Invalid, "not reported as loaded");
        row("the original as well", {0, false, false, false, ours + loaded(kOriginal)}, true, Kind::Invalid, "another image");
        row("the same path on another volume", {0, false, false, false, loaded("/Volumes/SystemDisk" + library)}, true, Kind::Invalid, "another image");
        row("the original from the cache as well", {0, false, false, false, ours + "dyld: loaded: " + kOriginal + "\n"}, true, Kind::Invalid, "another image");
        row("the original instead", {1, false, false, false, loaded(kOriginal) + same}, true, Kind::Invalid, "another image");
        row("cut output", {0, false, false, true, ours}, true, Kind::Invalid, "too much");
    }
    void judgesOneRun() {
        QFETCH(Run, run); QFETCH(bool, replaced); QFETCH(Kind, kind); QFETCH(QString, detail);
        const Result result = judge(run, kReported, replaced ? library : QString());
        QCOMPARE(int(result.kind), int(kind));
        QVERIFY2(result.detail.contains(detail), qPrintable(result.detail));
    }
    void aMissingLibraryIsNeverTheReportedFailure() {
        const QString output = "Library not loaded: /usr/lib/libExample.dylib\n  Referenced from: /a\n  Reason: image not found\n";
        const MissingSymbol reported = LauncherCore::diagnose(output);
        QVERIFY(reported.missingLibrary);
        QCOMPARE(int(judge({1, false, false, false, output}, reported, {}).kind), int(Kind::Other));
    }
    void decides_data() {
        QTest::addColumn<QList<int>>("controls"); QTest::addColumn<QList<int>>("patched"); QTest::addColumn<QString>("reason");
        const int F = int(Kind::FailedAsReported), W = int(Kind::Works), O = int(Kind::Other), I = int(Kind::Invalid);
        QTest::newRow("verified") << QList<int>{F, F, F} << QList<int>{W, W, W} << QString();
        QTest::newRow("control works once") << QList<int>{F, W, F} << QList<int>{W, W, W} << "without the patch";
        QTest::newRow("control fails otherwise") << QList<int>{F, F, O} << QList<int>{W, W, W} << "without the patch";
        QTest::newRow("control invalid") << QList<int>{I, F, F} << QList<int>{W, W, W} << "could not be judged";
        QTest::newRow("patched invalid") << QList<int>{F, F, F} << QList<int>{W, W, I} << "could not be judged";
        QTest::newRow("patched flaky") << QList<int>{F, F, F} << QList<int>{O, W, W} << "differ between runs";
        QTest::newRow("patched fails") << QList<int>{F, F, F} << QList<int>{F, F, F} << "still does not work";
        QTest::newRow("next problem") << QList<int>{F, F, F} << QList<int>{O, O, O} << "still does not work";
        QTest::newRow("too few controls") << QList<int>{F, F} << QList<int>{W, W, W} << "not all runs";
        QTest::newRow("too few patched") << QList<int>{F, F, F} << QList<int>{W, W} << "not all runs";
        QTest::newRow("no runs") << QList<int>{} << QList<int>{} << "not all runs";
    }
    void decides() {
        QFETCH(QList<int>, controls); QFETCH(QList<int>, patched); QFETCH(QString, reason);
        const auto results = [](const QList<int> &kinds) { QList<Result> out; for (int kind : kinds) out << as(Kind(kind)); return out; };
        const Verdict verdict = decide(as(Kind::FailedAsReported), results(controls), results(patched));
        QCOMPARE(verdict.verified, reason.isEmpty());
        QVERIFY2(verdict.reason.contains(reason) && verdict.reason.isEmpty() == verdict.verified, qPrintable(verdict.reason));
    }
    void theOriginalMustFailFirst() {
        const QList<Result> failed(kRuns, as(Kind::FailedAsReported)), works(kRuns, as(Kind::Works));
        for (Kind kind : {Kind::Works, Kind::Other, Kind::Invalid}) {
            const Verdict verdict = decide(as(kind), failed, works);
            QVERIFY(!verdict.verified && verdict.reason.contains("did not happen again"));
        }
    }
};
QTEST_GUILESS_MAIN(FixVerdictTest)
#include "fixverdict_test.moc"
