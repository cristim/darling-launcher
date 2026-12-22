// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightliescli.h"
#include "nightlyinstall.h"
#include "nightlystore.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <functional>

namespace NightlyCli {
// Same envelope as `apps list`; without --json an error is one line on err.
int finish(bool json, int exitCode, const QString &code, const QString &message, const QJsonObject &data, QTextStream &out, QTextStream &err) {
    if (json) {
        QJsonObject result{{"ok", exitCode == 0}, {"exitCode", exitCode}};
        if (exitCode) result["error"] = QJsonObject{{"code", code}, {"message", message}};
        else result["data"] = data;
        out << QJsonDocument(result).toJson(QJsonDocument::Compact) << '\n';
    } else if (exitCode) err << message << Qt::endl;
    out.flush();
    return out.status() == QTextStream::WriteFailed && !exitCode ? 4 : exitCode;
}
}

namespace {
using NightlyCli::finish;
const char *const kListUsage = "usage: darling-launcher nightly list [--json] [--limit N]\n" UNSIGNED_NOTICE;

int listVerb(const QUrl &baseUrl, const QStringList &args, QTextStream &out, QTextStream &err) {
    const bool json = args.contains("--json");
    bool badArgs = false, seenJson = false;
    int limit = 0;
    for (int i = 0; i < args.size() && !badArgs; ++i) {
        if (args[i] == "--json" && !seenJson) seenJson = true;
        else if (args[i] == "--limit" && !limit && i + 1 < args.size()) {
            limit = args[++i].toInt();
            badArgs = limit < 1 || limit > 1000;
        } else badArgs = true;
    }
    if (badArgs) return finish(json, 2, "invalid-input", kListUsage, {}, out, err);
    QList<Nightly> builds;
    QString error;
    int unrecognised = 0;
    if (!Nightlies::list(QSysInfo::currentCpuArchitecture(), &builds, &error, baseUrl, 30000, &unrecognised)) return finish(json, 3, "source-unavailable", error, {}, out, err);
    if (!json) err << UNSIGNED_NOTICE << Qt::endl;
    if (unrecognised) err << "note: " << unrecognised << " unrecognised object names under nightly/; builds may be hidden" << Qt::endl;
    builds = builds.mid(0, limit ? limit : 20);
    QJsonArray array;
    for (const Nightly &build : builds) {
        QStringList missing;
        QJsonObject files, problems;
        qint64 bytes = 0;
        const std::pair<const char *, const NightlyAsset *> assets[] = {{"macho", &build.macho}, {"host", &build.host}, {"sha256sums", &build.sums}};
        for (const auto &[key, asset] : assets) {
            if (asset->name.isEmpty()) {
                const QString why = build.problems.value(key);
                if (!why.isEmpty()) problems[key] = why;
                missing << (json || why.isEmpty() ? QString(key) : QString("%1 (%2)").arg(QString(key), why));
                continue;
            }
            bytes += asset->size;
            files[key] = QJsonObject{{"name", asset->name}, {"url", asset->url.toString()}, {"size", asset->size}, {"md5", QString::fromLatin1(asset->md5)}};
        }
        const QString modified = build.modified.toUTC().toString(Qt::ISODate); // empty when there is no usable file
        if (json) array.append(QJsonObject{{"id", build.id}, {"date", build.date.toString(Qt::ISODate)}, {"sha", build.sha},
                                           {"modified", modified.isEmpty() ? QJsonValue() : QJsonValue(modified)},
                                           {"complete", build.complete()}, {"tooOld", Nightlies::tooOld(build.date)}, {"missing", QJsonArray::fromStringList(missing)},
                                           {"problems", problems}, {"files", files}});
        else out << build.id << '\t' << (Nightlies::tooOld(build.date) ? "too-old" : build.complete() ? "complete" : "incomplete") << '\t' << bytes << '\t' << (modified.isEmpty() ? QString("-") : modified) << '\t'
                 << (missing.isEmpty() ? QString("-") : missing.join(',')) << '\n';
    }
    if (!json && builds.isEmpty()) out << "no nightlies\n";
    return finish(json, 0, {}, {}, {{"builds", array}, {"signed", false}, {"unrecognised", unrecognised}}, out, err);
}

struct Verb {
    const char *name;
    std::function<int(const QStringList &, QTextStream &, QTextStream &)> run;
    const char *usage;
};
}

int nightliesMainAt(const QUrl &baseUrl, const QStringList &args, QTextStream &out, QTextStream &err) {
    const Verb verbs[] = {
        {"list", [&](const QStringList &a, QTextStream &o, QTextStream &e) { return listVerb(baseUrl, a, o, e); }, kListUsage},
        {"install", [&](const QStringList &a, QTextStream &o, QTextStream &e) { return nightlyInstallMain(a, o, e, baseUrl); }, NIGHTLY_INSTALL_USAGE},
        {"installed", nightlyInstalledVerb, "usage: darling-launcher nightly installed [--json]"},
        {"remove", nightlyRemoveVerb, "usage: darling-launcher nightly remove <id> --yes [--json]"},
    };
    const bool help = args.contains("--help") || args.contains("-h");
    QStringList usage;
    for (const Verb &verb : verbs) {
        if (!help && args.value(0) == verb.name) return verb.run(args.mid(1), out, err);
        usage << verb.usage;
    }
    if (!help) return finish(args.contains("--json"), 2, "invalid-input", usage.join('\n'), {}, out, err);
    out << usage.join('\n') << Qt::endl;
    return out.status() == QTextStream::WriteFailed ? 4 : 0;
}

int nightliesMain(const QStringList &args, QTextStream &out, QTextStream &err) {
    static int argc = 1;
    static char name[] = "darling-launcher";
    static char *argv[] = {name, nullptr};
    QScopedPointer<QCoreApplication> app(QCoreApplication::instance() ? nullptr : new QCoreApplication(argc, argv));
    return nightliesMainAt(QUrl(Nightlies::kBucketUrl), args, out, err);
}
