// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixcli.h"
#include "appneedsapply.h"
#include "nightliescli.h"
#include "prefixplan.h"
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>

namespace {
using PrefixPlan::Item;
constexpr int kShown = 50; // per section of the text form
const char *const kUsage = "usage: darling-launcher prefix plan <prefix> --to ID [--from ID] [--json]\n"
    "  A dry run of moving <prefix> (absolute) to the nightly of --to; nothing is changed. --from names the nightly that\n"
    "  last started it, needed only when that is not recorded.\n"
    "  Exit codes: 0 planned, also when entries block; 2 usage; 3 refused; 4 output not written.";
// By PrefixPlan::Rule.
const char *const kReasons[] = {"", "var-tmp", "import", "same-as-new", "opaque", "launcher-file", "whiteout", "empty-tree",
                                "filled-directory", "directory", "stale", "hides-directory", "changed-system-file", "unknown"};
// File names are chosen by guests and archives: percent-encoded they are one safe line and still name the file.
QString encoded(const QByteArray &path) { return QString::fromLatin1(path.toPercentEncoding("/ ()+,=@")); }
QString reason(const Item &item) {
    return QString(kReasons[int(item.rule)]) + (item.markersUnknown ? ", overlay markers unknown" : "")
           + (item.newShips ? ", the new runtime ships this path" : "")
           + (item.entries > 1 ? QString(", tree of %1 entries").arg(item.entries) : QString());
}
QJsonArray json(const QVector<Item> &items) {
    QJsonArray out;
    for (const Item &item : items)
        out << QJsonObject{{"path", encoded(item.path)}, {"rule", int(item.rule)}, {"reason", kReasons[int(item.rule)]},
                           {"mode", qint64(item.mode)}, {"entries", item.entries}, {"new_ships", item.newShips},
                           {"markers_unknown", item.markersUnknown}};
    return out;
}
qint64 entries(const QVector<Item> &items) {
    qint64 total = 0;
    for (const Item &item : items) total += item.entries;
    return total;
}
void section(const char *title, const QVector<Item> &items, qint64 omitted, QTextStream &out) {
    if (items.isEmpty() && !omitted) return;
    out << '\n' << title << ":\n";
    for (const Item &item : items.mid(0, kShown)) out << "  " << encoded(item.path) << "\t(" << reason(item) << ")\n";
    const qint64 more = qMax<qint64>(0, items.size() - kShown) + omitted;
    if (more) out << "  ... and " << more << " more\n";
}
}

int prefixMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    const bool asJson = args.contains("--json");
    if (args.contains("--help") || args.contains("-h")) { out << kUsage << Qt::endl; return 0; }
    PrefixPlan::Request request;
    bool bad = args.value(0) != "plan", seenJson = false;
    for (int i = 1; i < args.size() && !bad; ++i) {
        const bool value = i + 1 < args.size() && !args[i + 1].isEmpty();
        if (args[i] == "--json" && !seenJson) seenJson = true;
        else if (args[i] == "--to" && request.to.isEmpty() && value) request.to = args[++i];
        else if (args[i] == "--from" && request.from.isEmpty() && value) request.from = args[++i];
        else if (!args[i].startsWith('-') && request.prefix.isEmpty()) request.prefix = args[i];
        else bad = true;
    }
    if (bad || request.prefix.isEmpty() || request.to.isEmpty())
        return NightlyCli::finish(asJson, 2, "invalid-input", kUsage, {}, out, err);
    PrefixPlan::Plan plan;
    QString error;
    // An error may repeat names from the prefix.
    if (!PrefixPlan::make(request, &plan, &error))
        return NightlyCli::finish(asJson, 3, "refused", AppNeeds::printable(error, 2000), {}, out, err);
    const PrefixPlan::Result &result = plan.result;
    const qint64 moved = entries(result.moves), blocking = entries(result.blocking);
    QJsonObject rules;
    for (int rule = 1; rule <= PrefixPlan::kRules; ++rule)
        if (result.counts[rule]) rules.insert(kReasons[rule], result.counts[rule]);
    if (!asJson) {
        out << "Prefix update plan, a dry run: nothing was changed.\n"
            << "prefix: " << AppNeeds::printable(request.prefix, 1000) << "\nfrom: " << plan.from << (plan.record.isEmpty() ? "" : " (from --from)")
            << "\nto: " << plan.to << '\n';
        if (!plan.record.isEmpty()) out << "the record of the prefix holds: " << AppNeeds::printable(plan.record, 1000) << '\n';
        out
            << "overlay feature history: not verifiable\n"
            << "scanned " << result.scanned << ": " << moved << " to move, " << blocking << " blocking, "
            << result.keptCount << " kept\n";
        if (result.held)
            out << "overlay opaque markers: unknown, nothing records that this prefix never ran with a setuid Darling. " << result.held
                << " entries are therefore held back as blocking.\n";
        section("Blocking", result.blocking, 0, out);
        section("Move", result.moves, 0, out);
        section("Kept", result.kept, result.keptOmitted, out);
    }
    QJsonObject data{
        {"format", "darling-prefix-plan"}, {"version", 1}, {"prefix", request.prefix}, {"from", plan.from}, {"to", plan.to},
        {"path_encoding", "percent"}, {"overlay_feature_history", "not verifiable"}, {"opaque_markers_known", plan.markersReadable},
        {"summary", QJsonObject{{"scanned", result.scanned}, {"move", moved}, {"blocking", blocking},
                                {"kept", result.keptCount}, {"held_for_markers", result.held}, {"by_reason", rules}}},
        {"blocking", json(result.blocking)}, {"move", json(result.moves)}, {"keep", json(result.kept)},
        {"keep_omitted", result.keptOmitted}};
    if (!plan.record.isEmpty()) data.insert("record_holds", plan.record);
    return NightlyCli::finish(asJson, 0, {}, {}, data, out, err);
}
