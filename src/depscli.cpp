// SPDX-License-Identifier: GPL-3.0-or-later
#include "depscli.h"
#include "appneedsapply.h"
#include "core.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>

namespace {
const char *const kHelp =
    "usage: darling-launcher deps check --prefix P --app BUNDLE --log FILE [--runtime-root R] [--volume V] [--json]\n"
    "  BUNDLE is below the prefix (Applications/X.app) or absolute. Without --volume, the one mounted macOS volume is used.\n"
    "  Reads library, framework bundle and language data messages; resource lookup and catalog lines are not read yet.\n"
    "       darling-launcher deps import --prefix P --app BUNDLE [--log FILE] [--runtime-root R] [--volume V] [--json]\n"
    "              [--executable SHA256 --agree KIND:NAME ...] [--over-limit] [--list]\n"
    "  --list shows and copies nothing, not even what was agreed before.\n"
    "  import copies only what you agreed to by name for this executable; run it without --agree to see the list. What\n"
    "  cannot be imported yet stays pending: run it again, also without --log. Without --volume the volume of the last\n"
    "  agreement is used, else the one mounted. --over-limit lifts 1 GiB and 16 frameworks per app.\n"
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
using AppNeeds::printable;
void text(const AppNeeds::Report &report, const QString &volume, QTextStream &out) {
    for (const AppNeeds::Item &item : report.items)
        out << item.status << '\t' << item.kind << '\t' << item.name << '\t' << item.detail << '\n';
    out << "macOS volume: " << (volume.isEmpty() ? QString("none") : printable(volume, 1000)) << (report.volumeAvailable ? "" : " (unavailable)") << '\n';
    if (report.logTruncated) out << "The log is too long: only its end was read.\n";
    if (report.itemsTruncated) out << "Too many missing items: only " << AppNeeds::kMaxItems << " are listed.\n";
}
QJsonObject json(const AppNeeds::Report &report, const QString &volume) {
    QJsonArray items;
    for (const AppNeeds::Item &item : report.items)
        items << QJsonObject{{"kind", item.kind}, {"name", item.name}, {"guest_path", item.guestPath},
                             {"status", item.status}, {"evidence", item.evidence}, {"detail", item.detail}};
    return {{"volume", QJsonObject{{"available", report.volumeAvailable}, {"path", printable(volume, 1000)}}},
            {"items", items},
            {"recognised", !report.items.isEmpty()},
            {"unchecked_relative", 0}, // @rpath and the like are only counted by the static check, which is not built yet
            {"truncated", QJsonObject{{"log", report.logTruncated}, {"items", report.itemsTruncated}}}};
}
}

int depsMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    return depsRun(args, out, err, LauncherCore::mountedMacVolumes);
}

int depsRun(const QStringList &args, QTextStream &out, QTextStream &err, const std::function<QStringList()> &mountedVolumes) {
    if (args == QStringList{"--help"}) { out << kHelp; return 0; }
    const bool importing = args.value(0) == "import";
    if (!importing && args.value(0) != "check") return usage(err, "the verbs are check and import");
    QStringList valued = {"--prefix", "--app", "--log", "--runtime-root", "--volume"};
    if (importing) valued << "--executable" << "--agree";
    QMap<QString, QString> values;
    QStringList agree;
    bool asJson = false, overLimit = false, listOnly = false;
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--json" && !asJson) asJson = true;
        else if (args[i] == "--over-limit" && importing && !overLimit) overLimit = true;
        else if (args[i] == "--list" && importing && !listOnly) listOnly = true;
        else if (valued.contains(args[i]) && !values.contains(args[i]) && i + 1 < args.size() && !args[i + 1].isEmpty()) {
            if (args[i] == "--agree") agree << args[i + 1];
            else values.insert(args[i], args[i + 1]);
            ++i;
        } else return usage(err, "bad or incomplete option");
    }
    for (const char *required : {"--prefix", "--app"})
        if (!values.contains(required)) return usage(err, QString(required) + " is required");
    if (!importing && !values.contains("--log")) return usage(err, "--log is required");
    if (agree.isEmpty() == values.contains("--executable")) return usage(err, "--agree and --executable go together");
    if (listOnly && !agree.isEmpty()) return usage(err, "--list does not take --agree");
    AppNeeds::Request request{values.value("--prefix"), values.value("--app"),
                              LauncherCore::configuredRuntimeTree(values.value("--runtime-root")),
                              values.value("--volume"), values.value("--log"), {}};
    QString mounted;
    if (!values.contains("--volume")) {
        const QStringList volumes = mountedVolumes();
        if (volumes.size() == 1) mounted = volumes.first();
        if (!importing) request.volume = mounted; // import asks the stored volume first
    }
    AppNeeds::ApplyReport applied;
    AppNeeds::Report &report = applied.report;
    QString code, error;
    const bool ok = importing ? AppNeeds::apply({request, AppNeeds::needsStore(), agree, values.value("--executable"), overLimit, {}, {}, mounted, listOnly},
                                                &applied, &code, &error)
                              : AppNeeds::check(request, &report, &code, &error);
    const QString volume = importing ? applied.volume : request.volume;
    if (!ok) {
        if (asJson) out << document({{"error", QJsonObject{{"code", code}, {"message", error}}}}) << '\n';
        err << "error: " << error << "\n";
        return 1;
    }
    if (asJson) {
        QJsonObject body = json(report, volume);
        if (importing) {
            QJsonArray offers;
            for (const AppNeeds::Offer &offer : std::as_const(applied.offers))
                offers << QJsonObject{{"token", offer.token}, {"bytes", offer.bytes}, {"framework_resources", offer.resources}};
            body.insert("executable_sha256", applied.executable);
            body.insert("agreed", QJsonArray::fromStringList(applied.agreed));
            body.insert("agreement_dropped", applied.forgotten);
            body.insert("needs_agreement", offers);
        }
        out << document(body) << '\n';
    } else {
        if (applied.forgotten) out << "The app's executable changed: what you agreed to before no longer counts.\n";
        text(report, volume, out);
        if (report.items.isEmpty()) out << "This check found nothing it knows in the log; that does not mean the app works.\n";
        if (!applied.offers.isEmpty()) {
            out << "Not imported without your agreement:\n";
            QString command = "darling-launcher deps import";
            bool shown = true; // what cannot be printed as it is cannot be printed as a command
            const auto word = [&](const QString &value) {
                shown = shown && printable(value, int(value.size())) == value;
                command += ' ' + (value.startsWith("--") ? value : LauncherCore::shellQuote(value));
            };
            for (int i = 1; i < args.size(); ++i) {
                if (args[i] == "--executable" || args[i] == "--agree" || args[i] == "--volume") { ++i; continue; }
                if (args[i] != "--json" && args[i] != "--list") word(args[i]);
            }
            // the one that was listed, also when it was only the one mounted: another may be mounted by the time it is run
            if (!volume.isEmpty()) { word("--volume"); word(volume); }
            command += " --executable " + applied.executable;
            for (const AppNeeds::Offer &offer : std::as_const(applied.offers)) {
                out << "  " << offer.token << '\t'
                    << (offer.bytes < 0 ? QString("size unknown") : FrameworkResources::formatBytes(quint64(offer.bytes)));
                if (!offer.resources.isEmpty()) out << "\twith the resources of " << printable(offer.resources) << ".framework";
                out << '\n';
                command += " --agree " + LauncherCore::shellQuote(offer.token);
            }
            if (shown) out << "To agree to exactly these for this executable:\n  " << command << '\n';
            else out << "A path holds control or invisible characters, so the command is not printed. Add --executable " << applied.executable
                     << " and one --agree per line above.\n";
        }
    }
    for (const AppNeeds::Item &item : std::as_const(report.items))
        if (item.status == "failed") return 1;
    return report.satisfied() ? 0 : 3;
}
