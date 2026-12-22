// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "fixverdict.h"
#include <functional>

// Verifies a patch for a missing symbol: reproduces the failure in the user's prefix, builds the library without and
// with the patch, and runs the app with each in turn. The libraries are given to one process at a time through dyld's
// search path; nothing is installed. A run has the user's rights, so the caller asks for consent first.
namespace FixVerify {
struct Options {
    QString prefix, launcher;   // the launcher of an installed nightly
    QString app;                // guest path of the app's executable
    MissingSymbol failure;
    QString source, build;      // the component tree: configured source and its ninja build folder
    QString clone, repository, base, patch, tree; // as darling-verify-build.py takes them
    // Only tests change what follows.
    QString buildTool;          // empty: the embedded darling-verify-build.py
    int warmUpMs = 120000, failureLimitMs = 60000, minWorkMs = 30000, maxWorkMs = 120000, shutdownMs = 30000, stoppedMs = 30000;
    int buildMs = 60 * 60 * 1000;
    qint64 outputLimit = 8 << 20, minFreeBytes = qint64(2) << 30;
};
struct Hooks {
    std::function<void(const QString &)> progress; // may be empty
    // Asked once, after the build and before any run of a built library. No consent without it.
    std::function<bool()> consent;
    std::function<bool()> cancelled; // may be empty; asked often
};
struct Run {
    QString name;
    FixVerdict::Result result;
    double seconds = 0;
};
struct Result {
    bool verified = false, cancelled = false;
    QString reason;
    QList<Run> runs;
    QString record;   // the record on disk; empty when nothing was started
    QString leftover; // why the built libraries are still on disk; normally empty
};
// Blocks for the whole verification and calls the hooks on the calling thread: run it off the GUI thread.
Result verify(const Options &options, const Hooks &hooks);

// A verification whose launcher died during a run: the app may still be running with a built library.
struct Interrupted { QString prefix, launcher; };
// Call at start. Deletes the built libraries that a dead launcher left behind; returns the prefixes still in use.
QList<Interrupted> sweep();
}
