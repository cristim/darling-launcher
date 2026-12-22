// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "troubleshooting.h"

namespace AgentRun {
// Start program from the main thread with exactly this environment, write input to its stdin and close it.
// The run ends when the starting process does.
struct Command {
    QString program;
    QStringList arguments;
    QProcessEnvironment environment;
    QByteArray input;
    QString error;
    bool valid() const { return error.isEmpty(); }
};
// Wraps a background agent run in bubblewrap. The workspace must be under the launcher's workspaces;
// access.directories (read-only) under its data directory or userCheckout, which the caller passes only for
// a checkout the user named for this fix.
// There is no unsandboxed fallback: any problem is returned as an error.
Command sandboxed(const QString &agent, const QString &prompt, const QString &workspace,
                  const LauncherTroubleshooting::AgentAccess &access = {}, const QString &userCheckout = {});
}
