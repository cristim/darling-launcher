// SPDX-License-Identifier: GPL-3.0-or-later
#include "systemresourcescli.h"
#include "frameworkscli.h"
#include "systemresources.h"

int systemResourcesImportMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    return resourceImportMain("system-resources-import", args, out, err,
        [](const QString &volume, const QString &prefix, const QStringList &only, FrameworkResources::Plan *plan, QString *error) {
            return SystemResources::buildPlan(volume, prefix, plan, error, only);
        },
        [](const FrameworkResources::Plan &plan) { return SystemResources::summarize(plan); });
}
