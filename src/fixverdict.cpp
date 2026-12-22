// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverdict.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>

namespace {
const QString kHostRoot = "/Volumes/SystemRoot"; // where a guest sees the host's files

QString hostFile(const QString &image) {
    if (!image.startsWith(kHostRoot + "/")) return {};
    const QString path = image.mid(kHostRoot.size()), canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() ? path : canonical;
}
// Why the run did not use the replacing library, and only that one. The line format is that of
// tools/darling_run/evidence.py (_LOADED); images from the shared cache come without a UUID.
QString notReplaced(const QString &output, const QString &overrideFile) {
    static const QRegularExpression line(R"(^dyld(?:\[\d+\])?: (?:loaded: (?:<[0-9A-Fa-f-]{36}> )?|<[0-9A-Fa-f-]{36}> )(/.+)$)", QRegularExpression::MultilineOption);
    const QString name = QFileInfo(overrideFile).fileName();
    bool loaded = false;
    for (auto matches = line.globalMatch(output); matches.hasNext();) {
        const QString image = matches.next().captured(1).trimmed();
        if (hostFile(image) == overrideFile) loaded = true;
        else if (QFileInfo(image).fileName() == name) return "another image has the name of the replaced library: " + image;
    }
    return loaded ? QString() : QString("the replaced library was not reported as loaded");
}
// The first sign of a failure that an exit code or a running app would hide.
QString failureLine(const QString &output) {
    static const QRegularExpression sign(R"(^.*(?:Symbol not found:|Library not loaded:|Terminating app due to uncaught exception|unrecognized selector sent to).*$|^signal: \w+ \(\d+\).*$)",
                                         QRegularExpression::MultilineOption);
    return sign.match(output).captured(0).trimmed().left(300);
}
}

namespace FixVerdict {
Result judge(const Run &run, const MissingSymbol &reported, const QString &overrideFile) {
    if (run.truncated) return {Kind::Invalid, "the app printed too much to be judged"};
    if (!overrideFile.isEmpty())
        if (const QString why = notReplaced(run.output, overrideFile); !why.isEmpty()) return {Kind::Invalid, why};
    const bool failed = !run.stoppedAtLimit && (run.signalled || run.exitCode != 0);
    const MissingSymbol now = LauncherCore::diagnose(run.output);
    // With a replaced library, dyld names that file as the one that lacks the symbol.
    const bool sameImage = now.expectedIn == reported.expectedIn || (!overrideFile.isEmpty() && hostFile(now.expectedIn) == overrideFile);
    if (failed && now.valid() && !now.missingLibrary && !reported.missingLibrary && now.symbol == reported.symbol && sameImage)
        return {Kind::FailedAsReported, "failed as reported: " + now.symbol + " is missing"};
    if (const QString line = failureLine(run.output); !line.isEmpty()) return {Kind::Other, line};
    if (failed) return {Kind::Other, (run.signalled ? "ended by signal " : "ended with exit code ") + QString::number(run.exitCode)};
    return {Kind::Works, run.stoppedAtLimit ? "still running when the time was up" : "exited normally"};
}

Verdict decide(const Result &original, const QList<Result> &controls, const QList<Result> &patched) {
    if (original.kind != Kind::FailedAsReported) return {false, "the reported failure did not happen again: " + original.detail};
    if (controls.size() != kRuns || patched.size() != kRuns) return {false, "not all runs were made"};
    for (const Result &run : controls + patched)
        if (run.kind == Kind::Invalid) return {false, "a run could not be judged: " + run.detail};
    const auto is = [](Kind kind) { return [kind](const Result &run) { return run.kind == kind; }; };
    if (!std::all_of(controls.begin(), controls.end(), is(Kind::FailedAsReported)))
        return {false, "without the patch, the app did not fail the same way every time"};
    if (std::all_of(patched.begin(), patched.end(), is(Kind::Works))) return {true, {}};
    if (std::any_of(patched.begin(), patched.end(), is(Kind::Works))) return {false, "with the patch, the results differ between runs"};
    return {false, "with the patch, the app still does not work: " + patched.first().detail};
}
}
