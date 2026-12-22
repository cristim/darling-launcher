// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>

// Takes a coding agent's edits out of a workspace it controlled. Nothing in that workspace is trusted:
// git never runs there and its .git is never read. cleanClone and its parent folder must be launcher-owned
// and not writable by the agent.
namespace AgentHarvest {
struct Limits {
    qint64 maxFileBytes = 64 * 1024 * 1024;
    int maxEntries = 200000;
    int maxDepth = 64;
};
struct Result {
    QByteArray patch;
    QStringList changed;     // both sides of a rename are listed
    QStringList execChanged; // executable bit set, cleared, or set on a new file
    QString error;           // non-empty: patch and lists are empty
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
