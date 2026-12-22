// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core.h"

// Decides from finished app runs whether a patched library fixes a missing symbol. It guards against honest mistakes
// only: the code under test writes the output that is judged here.
namespace FixVerdict {
constexpr int kRuns = 3; // of the control and of the patched library, alternating

struct Run {
    int exitCode = 0;
    bool signalled = false;
    bool stoppedAtLimit = false; // still running when its time was up, then stopped by the launcher
    bool truncated = false;      // output beyond the size limit was dropped
    QString output;              // with DYLD_PRINT_LIBRARIES and DARLING_CRASH_REPORT set
};
enum class Kind { FailedAsReported, Works, Other, Invalid };
struct Result {
    Kind kind;
    QString detail; // for the user; may quote the app's output, so never for a PR
};
// overrideFile is the canonical host path of the replacing library, empty for a run without one.
Result judge(const Run &run, const MissingSymbol &reported, const QString &overrideFile);

struct Verdict {
    bool verified = false;
    QString reason;
};
// original is the run without any replaced library; the control library was built from unedited source.
Verdict decide(const Result &original, const QList<Result> &controls, const QList<Result> &patched);
}
