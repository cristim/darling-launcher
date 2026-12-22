// SPDX-License-Identifier: GPL-3.0-or-later
#include "depscli.h"
#include "appneeds.h"
#include "core.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>

namespace {
const char *const kHelp =
    "usage: darling-launcher deps check --prefix P --app BUNDLE --log FILE [--runtime-root R] [--volume V] [--json]\n"
    "  BUNDLE is below the prefix (Applications/X.app) or absolute. Without --volume, the one mounted macOS volume is used.\n"
    "  Reads library, framework bundle and language data messages; resource lookup and catalog lines are not read yet.\n"
    "  \"recognised\": false means this check found nothing it knows; that does not mean the app works.\n"
    "exit codes: 0 nothing outstanding, 3 outstanding (or part of the log was not read), 1 failed, 2 usage\n";
int usage(QTextStream &err, const QString &why) {
    err << "usage error: " << why << "\n" << kHelp;
    return 2;
}
QByteArray document(QJsonObject body) {
    body.insert("format", "darling-app-needs");
    body.insert("version", 1);
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}
QJsonObject json(const AppNeeds::Report &report) {
    QJsonArray items;
    for (const AppNeeds::Item &item : report.items)
        items << QJsonObject{{"kind", item.kind}, {"name", item.name}, {"guest_path", item.guestPath},
                             {"status", item.status}, {"evidence", item.evidence}, {"detail", item.detail}};
    return {{"volume", QJsonObject{{"available", report.volumeAvailable}}},
            {"items", items},
            {"recognised", !report.items.isEmpty()},
            {"unchecked_relative", 0}, // @rpath and the like are only counted by the static check, which is not built yet
            {"truncated", QJsonObject{{"log", report.logTruncated}, {"items", report.itemsTruncated}}}};
}
}

int depsMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    if (args == QStringList{"--help"}) { out << kHelp; return 0; }
    if (args.value(0) != "check") return usage(err, "the only verb is check");
    static const QStringList valued = {"--prefix", "--app", "--log", "--runtime-root", "--volume"};
    QMap<QString, QString> values;
    bool asJson = false;
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--json" && !asJson) asJson = true;
        else if (valued.contains(args[i]) && !values.contains(args[i]) && i + 1 < args.size() && !args[i + 1].isEmpty()) {
            values.insert(args[i], args[i + 1]);
            ++i;
        } else return usage(err, "bad or incomplete option");
    }
    for (const char *required : {"--prefix", "--app", "--log"})
        if (!values.contains(required)) return usage(err, QString(required) + " is required");
    AppNeeds::Request request{values.value("--prefix"), values.value("--app"),
                              LauncherCore::configuredRuntimeTree(values.value("--runtime-root")),
                              values.value("--volume"), values.value("--log")};
    if (!values.contains("--volume")) {
        const QStringList mounted = LauncherCore::mountedMacVolumes();
        if (mounted.size() == 1) request.volume = mounted.first();
    }
    AppNeeds::Report report;
    QString code, error;
    if (!AppNeeds::check(request, &report, &code, &error)) {
        if (asJson) out << document({{"error", QJsonObject{{"code", code}, {"message", error}}}}) << '\n';
        err << "error: " << error << "\n";
        return 1;
    }
    if (asJson) out << document(json(report)) << '\n';
    else {
        for (const AppNeeds::Item &item : report.items)
            out << item.status << '\t' << item.kind << '\t' << item.name << '\t' << item.detail << '\n';
        if (!report.volumeAvailable) out << "The macOS volume is unavailable.\n";
        if (report.logTruncated) out << "The log is too long: only its end was read.\n";
        if (report.itemsTruncated) out << "Too many missing items: only the first " << AppNeeds::kMaxItems << " are listed.\n";
        if (report.items.isEmpty()) out << "This check found nothing it knows in the log; that does not mean the app works.\n";
    }
    return report.satisfied() ? 0 : 3;
}
