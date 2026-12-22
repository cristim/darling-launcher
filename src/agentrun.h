// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "troubleshooting.h"

namespace AgentRun {
constexpr int kMaxRunSeconds = 4 * 60 * 60;
constexpr qint64 kMinMemoryBytes = 16 << 20, kMinTmpfsBytes = 1 << 20;
// Exit codes of a run that did not finish, so that neither passes for done or cancelled.
constexpr int kOutOfMemoryExit = 123, kTimedOutExit = 124;
// Caps on one run. A claude or codex login must outlast seconds, which is why the default is short.
struct Limits {
    int seconds = 30 * 60;
    qint64 memoryBytes = 4LL << 30, tmpBytes = 512 << 20, homeBytes = 256 << 20, shmBytes = 64 << 20;
};
// Start program from the main thread with exactly this environment, write input to its stdin and close it.
// The run ends when the starting process does.
struct Command {
    QString program;
    QStringList arguments;
    QProcessEnvironment environment;
    QByteArray input;
    QString error;
    QString warning; // a protection this run goes without
    bool valid() const { return error.isEmpty(); }
};
// Wraps a background agent run in bubblewrap. The workspace must be under the launcher's source-fixes folder;
// access.directories (read-only) under its data directory or userCheckout, which the caller passes only for
// a checkout the user named for this fix.
// There is no unsandboxed fallback: any problem is returned as an error.
// Why no sandboxed run can start on this system (no usable bubblewrap or python); empty when one can.
QString unavailable();
// Why this agent is never run sandboxed; empty when it can be.
QString refusal(const QString &agent);
// Why a run of this agent would fail at once: not installed, not signed in, or a login ending before the run
// limit. Checked before anything is downloaded; empty when nothing is wrong.
QString precheck(const QString &agent, const Limits &limits = {});
// Whether a run can be given a memory limit in this session.
bool memoryLimitAvailable();
Command sandboxed(const QString &agent, const QString &prompt, const QString &workspace,
                  const LauncherTroubleshooting::AgentAccess &access = {}, const QString &userCheckout = {},
                  const Limits &limits = {});
}
