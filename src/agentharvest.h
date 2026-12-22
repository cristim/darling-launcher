// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>

// Takes a coding agent's edits out of a workspace it controlled. Nothing in that workspace is trusted:
// git never runs there and its .git is never read. cleanClone and its parent folder must be launcher-owned
// and not writable by the agent.
namespace AgentHarvest {
// For files the agent can reach (proposal.json, AGENT.log): no symlink in any component below the workspace,
// regular files with one link, capped size. A missing file reads as success with *exists false.
bool readWorkspaceFile(const QString &workspace, const QString &name, qint64 maxBytes, QByteArray *data, bool *exists, QString *error);
// Creates the file if needed. Refuses when the result would exceed maxBytes.
bool appendWorkspaceFile(const QString &workspace, const QString &name, const QByteArray &data, qint64 maxBytes, QString *error);
}
