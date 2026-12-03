// SPDX-License-Identifier: GPL-3.0-or-later
#include "systemresourcescli.h"
#include "frameworkscli.h"
#include "systemresources.h"

int systemResourcesImportMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    const QString extra = " [--path /ABS/MACOS/PATH]... [--link /ABS/PATH=TARGET]... [--list-file FILE] [--list]";
    if (args == QStringList{"--help"})
        return resourceImportMain("system-resources-import", args, out, err, {}, {}, extra);
    QStringList rest, paths, links;
    QString listFile = SystemResources::listFilePath();
    bool list = false, listFileGiven = false;
    for (int i = 0; i < args.size(); ++i) {
        QStringList *target = args[i] == "--path" ? &paths : args[i] == "--link" ? &links : nullptr;
        if (args[i] == "--list" && !list) { list = true; continue; }
        if (args[i] == "--list-file" && !listFileGiven && i + 1 < args.size() && !args[i + 1].isEmpty()) { listFile = args[++i]; listFileGiven = true; continue; }
        if (target && i + 1 < args.size() && !args[i + 1].isEmpty()) { target->append(args[++i]); continue; }
        rest << args[i]; // anything else, including a malformed option, is for the shared parser to reject
    }
    if (list && !rest.isEmpty()) {
        err << "Invalid or unsupported arguments with --list: " << rest.join(' ') << '\n'
            << "usage: darling-launcher system-resources-import --volume DIR --prefix DIR [--only NAME[,NAME...]] [--dry-run] [--yes]" << extra << Qt::endl;
        return 2;
    }
    QString error;
    QList<SystemResources::Resource> table = SystemResources::resources(), fromFile;
    if (!SystemResources::loadListFile(listFile, &fromFile, &error)) { err << error << Qt::endl; return 1; }
    for (const SystemResources::Resource &r : fromFile)
        if (SystemResources::findResource(table, r) < 0) table.append(r);
    int attachIndex = -1;
    for (const QString &path : paths) {
        SystemResources::Resource r;
        if (!SystemResources::adHocResource(path, &r, &error)) { err << error << Qt::endl; return 1; }
        int idx = SystemResources::findResource(table, r);
        if (idx < 0) { idx = table.size(); table.append(r); }
        if (attachIndex < 0) attachIndex = idx;
    }
    if (!links.isEmpty() && attachIndex < 0) { err << "--link needs a --path to attach to" << Qt::endl; return 2; }
    for (const QString &spec : links) {
        const int eq = spec.indexOf('=');
        QString rel;
        if (eq <= 0 || !SystemResources::parseGuestPath(spec.left(eq), &rel, &error)) { err << (eq <= 0 ? "--link needs /ABS/PATH=TARGET: " + spec : error) << Qt::endl; return eq <= 0 ? 2 : 1; }
        const SystemResources::Link link{rel, spec.mid(eq + 1)};
        if (!SystemResources::validateLink(table[attachIndex].name, link, &error)) { err << error << Qt::endl; return 1; }
        bool duplicate = false;
        for (const SystemResources::Link &existing : table[attachIndex].links) {
            if (existing.path == link.path) {
                if (existing.target != link.target) {
                    err << table[attachIndex].name + ": conflicting symlink targets for " + link.path + ": " + existing.target + " vs " + link.target << Qt::endl;
                    return 1;
                }
                duplicate = true;
                break;
            }
        }
        if (!duplicate) table[attachIndex].links.append(link);
    }
    if (list) {
        for (const auto &r : table) {
            out << r.name << "\t" << r.source << "\t" << (r.required ? "required" : "optional");
            for (const auto &l : r.links) out << "\tlink " << l.path << " -> " << l.target;
            out << Qt::endl;
        }
        return 0;
    }
    return resourceImportMain("system-resources-import", rest, out, err,
        [table](const QString &volume, const QString &prefix, const QStringList &only, FrameworkResources::Plan *plan, QString *error) {
            return SystemResources::buildPlan(volume, prefix, plan, error, only, table);
        },
        [](const FrameworkResources::Plan &plan) { return SystemResources::summarize(plan); }, extra);
}
