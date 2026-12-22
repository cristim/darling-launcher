// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <functional>

// Takes a coding agent's edits out of a workspace it controlled. Nothing in that workspace is trusted:
// git never runs there and its .git is never read. cleanClone and its parent folder must be launcher-owned
// and not writable by the agent. The caller guarantees that the agent's sandbox and every process in it have
// exited before patch() runs; nothing here checks it. Nothing looks for secrets in the patch either: the user's
// review is the only guard.
namespace AgentHarvest {
// The largest patch a draft PR takes; also the cap on the changed content that goes into one.
constexpr qint64 PatchLimit = 1024 * 1024;
struct Limits {
    qint64 maxFileBytes = 64 * 1024 * 1024;
    int maxEntries = 200000;
    int maxDepth = 64;
    qint64 maxChangedBytes = PatchLimit;
    std::function<bool()> cancelled;
    std::function<void(const QByteArray &path)> beforeOpen; // test seam: runs before a listed entry is opened
};
struct Result {
    QByteArray patch;
    QString tree;            // id of the tree the patch produces on baseSha
    QStringList changed;     // both sides of a rename are listed
    QStringList execChanged; // executable bit set, cleared, or set on a new file
    QStringList sensitive;   // .github/, .gitignore, mode changes and case collisions, to confirm
    QStringList excluded;    // new binary and ignored files, left out of the patch
    QString error;           // non-empty: everything else is empty
};
// The agent's source tree inside its workspace.
QString sourceDir(const QString &workspace);
// Creates sourceDir(workspace) as a standalone repository holding baseSha. It must not exist yet.
bool prepare(const QString &cleanClone, const QString &baseSha, const QString &workspace, QString *error);
Result patch(const QString &cleanClone, const QString &baseSha, const QString &workspace, const Limits &limits = {});

// For files the agent can reach (proposal.json, AGENT.log): no symlink in any component below the workspace,
// regular files with one link, capped size. A missing file reads as success with *exists false.
bool readWorkspaceFile(const QString &workspace, const QString &name, qint64 maxBytes, QByteArray *data, bool *exists, QString *error);
// Creates the file if needed. Refuses when the result would exceed maxBytes.
bool appendWorkspaceFile(const QString &workspace, const QString &name, const QByteArray &data, qint64 maxBytes, QString *error);
}
