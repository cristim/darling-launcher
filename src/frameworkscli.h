// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "frameworkresources.h"
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <functional>

// `darling-launcher frameworks-import --volume DIR --prefix DIR [--only NAME[,NAME...]] [--dry-run] [--yes]`: the headless form of the
// "Import framework resources" button. args are the arguments after "frameworks-import". --dry-run prints the plan
// and the size estimate and copies nothing; without --yes the plan is printed and nothing is copied either, because
// the import needs a confirmation (the GUI asks in a dialog). --only limits the import to the named framework bundles
// (base names, nested frameworks included); a name that matches no bundle fails with exit 1.
// Exit codes: 0 done or dry run, 1 refused or failed (one line on err), 2 usage or missing confirmation.
int frameworksImportMain(const QStringList &args, QTextStream &out, QTextStream &err);

// The command line shared by every plan-then-copy resource import: `<command> --volume DIR --prefix DIR [--only NAME[,NAME...]]
// [--dry-run] [--yes]` with the exit codes above. `plan` builds the plan for the volume, prefix and --only names and
// `summary` prints it; the copy is FrameworkResources::applyPlan.
using ResourcePlanner = std::function<bool(const QString &volume, const QString &prefix, const QStringList &only, FrameworkResources::Plan *plan, QString *error)>;
using ResourceSummary = std::function<QString(const FrameworkResources::Plan &)>;
int resourceImportMain(const QString &command, const QStringList &args, QTextStream &out, QTextStream &err,
                       const ResourcePlanner &plan, const ResourceSummary &summary, const QString &extraUsage = {});
