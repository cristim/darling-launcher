// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QString>
#include <functional>

// The launcher's side of a background fix: the folder the agent works in and the source it starts from.
// Only the workspace is ever writable by the agent; the clean clone, the base commit and the saved patch are not.
namespace FixRun {
// darlinghq/<repo> proposed for a missing library. A guess: the user confirms or changes it before the run.
QString proposedRepo(const QString &library);
bool validRepo(const QString &repo);
// Why a repository of this size should not be cloned into folder; empty when there is room.
QString spaceProblem(const QString &folder, qint64 repoBytes);
struct Source { QString workspace, cleanClone, base, error; };
// Updates the launcher's own clone of repo and makes a new workspace holding the report and that source.
// Blocks and uses the network: run it off the GUI thread. url exists for tests and skips the space check; empty means github.com.
// base is the commit to start from, which the default branch must contain; empty means its newest one.
Source prepare(const QString &repo, const QByteArray &report, const std::function<bool()> &cancelled = {}, const QString &url = {}, const QString &base = {});
// Keeps the harvested patch outside the workspace and returns its path; empty on failure.
QString savePatch(const QString &workspace, const QByteArray &patch, QString *error);
}
