// SPDX-License-Identifier: GPL-3.0-or-later
#include "frameworkscli.h"
#include "core.h"

int resourceImportMain(const QString &command, const QStringList &args, QTextStream &out, QTextStream &err,
                       const ResourcePlanner &planner, const ResourceSummary &summary, const QString &extraUsage) {
    const QString usage = "usage: darling-launcher " + command + " --volume DIR --prefix DIR [--runtime-root DIR] [--only NAME[,NAME...]] [--dry-run] [--yes]" + extraUsage;
    if (args == QStringList{"--help"}) { out << usage << Qt::endl; return 0; }
    QString volume, prefix, only, runtimeRoot; bool dryRun = false, yes = false;
    for (int i = 0; i < args.size(); ++i) {
        if (args[i] == "--dry-run" && !dryRun) { dryRun = true; continue; }
        if (args[i] == "--yes" && !yes) { yes = true; continue; }
        QString *target = args[i] == "--volume" ? &volume : args[i] == "--prefix" ? &prefix : args[i] == "--only" ? &only : args[i] == "--runtime-root" ? &runtimeRoot : nullptr;
        if (!target || i + 1 >= args.size() || args[i + 1].isEmpty() || !target->isEmpty()) { err << usage << Qt::endl; return 2; }
        *target = args[++i];
    }
    if (volume.isEmpty() || prefix.isEmpty() || (dryRun && yes)) { err << usage << Qt::endl; return 2; }
    QStringList names;
    if (!only.isEmpty()) {
        for (const QString &name : only.split(',')) names << name.trimmed();
        if (names.contains("")) { err << usage << Qt::endl; return 2; }
        names.removeDuplicates();
    }
    FrameworkResources::Plan plan; QString error;
    if (!planner(volume, prefix, names, &plan, &error)) { err << error << Qt::endl; return 1; }
    const QString runtime = LauncherCore::configuredRuntimeTree(runtimeRoot);
    if (runtime.isEmpty()) { err << "Cannot tell which Darling runtime this prefix runs on (no System/Library below the runtime root or its libexec/darling); pass --runtime-root DIR. Nothing was copied." << Qt::endl; return 1; }
    FrameworkResources::excludeRuntime(&plan, runtime);
    err << "Darling runtime: " << runtime << Qt::endl; // stdout stays the plan and result that scripts read
    out << summary(plan);
    const QString blocked = FrameworkResources::requiredConflictMessages(plan); // a required item that differs is a failure, never "already present"
    if (dryRun) { out << "Dry run: nothing was copied." << Qt::endl; if (!blocked.isEmpty()) { err << blocked; return 1; } return 0; }
    if (!yes) { err << "Nothing was copied. Re-run with --yes to import " << FrameworkResources::formatBytes(plan.bytes) << ", or with --dry-run to only see the plan." << Qt::endl; return 2; }
    if (plan.entries.isEmpty()) {
        if (!blocked.isEmpty()) { err << blocked; return 1; }
        out << (plan.conflicts.isEmpty() ? "Already present: nothing to copy." : "Nothing to copy: the items that differ were left unchanged.") << Qt::endl;
        return 0;
    }
    FrameworkResources::Result result;
    if (!FrameworkResources::applyPlan(volume, prefix, runtime, plan, &result, &error)) { err << error << Qt::endl; return 1; }
    out << QString("Imported %1 files (%2), %3 directories, %4 symlinks; %5 cloned, %6 appeared meanwhile and were left alone.")
               .arg(result.files).arg(FrameworkResources::formatBytes(result.bytes)).arg(result.directories).arg(result.symlinks)
               .arg(result.reflinked).arg(result.appeared) << Qt::endl;
    if (!blocked.isEmpty()) { err << blocked; return 1; }
    return 0;
}

int frameworksImportMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    return resourceImportMain("frameworks-import", args, out, err,
        [](const QString &volume, const QString &prefix, const QStringList &only, FrameworkResources::Plan *plan, QString *error) {
            return FrameworkResources::buildPlan(volume, prefix, plan, error, {}, only);
        },
        [](const FrameworkResources::Plan &plan) { return FrameworkResources::summarize(plan); });
}
