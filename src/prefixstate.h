// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QString>
#include <QStringList>
#include <functional>

// Is the Darling server for a prefix up? While it runs, the prefix path is the overlay's merged view,
// so the upper layer must not be touched. Mirrors darling.c getInitProcess and darlingserver's socket path.
namespace PrefixState {
// True unless a connect() to the socket definitively fails (absent file or ECONNREFUSED).
bool socketMayBeLive(const QString &socketPath);

struct ProcFs {
    QString procRoot = "/proc";
    std::function<bool(const QString &socketPath)> socketMayBeLive = &PrefixState::socketMayBeLive;
};

// The ProcFs every check uses unless it is given one. Tests change it to stand in for a guest.
ProcFs &systemProcFs();

// Fails closed: anything other than "no live socket and no pid file, or a pid file whose
// /proc/<pid> is definitively absent" counts as running, and `why` says which doubt applied.
bool prefixRunning(const QString &prefix, const ProcFs &procFs = systemProcFs(), QString *why = nullptr);

// The one gate for writing into a prefix: takes <prefix>/.darling-launcher/lock and refuses a prefix that may be
// running. `what` completes "Refusing to change ...". Returns the descriptor (close it to unlock) or -1.
int lockStopped(const QString &prefix, const QString &what, QString *error, const ProcFs &procFs = systemProcFs());

// For a writer that holds the lock, asked again before each file: nothing stops a guest from starting meanwhile.
bool stillStopped(const QString &prefix, QString *error, const ProcFs &procFs = systemProcFs());

// "pid command" for the prefix's darlingserver and everything below it, control characters removed; empty when that
// cannot be told, also when the pid in the prefix now belongs to another program.
QStringList prefixProcesses(const QString &prefix, const ProcFs &procFs = systemProcFs());
}
