// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightliescli.h"
#include "core.h"
#include "discovery.h"
#include "nightlyinstall.h"
#include "nightlyruntime.h"
#include "nightlystore.h"
#include "prefixinit.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSysInfo>
#include <QTimer>
#include <csignal>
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

const char *const kUseUsage = "usage: darling-launcher nightly use <id> [--prefix DIR] [--json]";

// The command that stops what runs in <prefix>: with the launcher recorded for it, else <fallback>.
QString stopCommand(const QString &prefix, const QString &fallback) {
    QString launcher = NightlyRuntime::recordedLauncher(prefix);
    if (launcher.isEmpty()) launcher = fallback;
    const QString mode = NightlyRuntime::id(launcher).isEmpty() ? "" : "DARLING_ROOTLESS=1 ";
    return "DPREFIX=" + LauncherCore::shellQuote(prefix) + ' ' + mode + LauncherCore::shellQuote(launcher) + " shutdown";
}

volatile std::sig_atomic_t stopRequested = 0;

// What picking a nightly in the GUI does: initialize the prefix, and only then save the choice. Without --prefix the
// prefix all nightlies share.
int useVerb(QStringList args, QTextStream &out, QTextStream &err) {
    const bool json = args.removeOne("--json");
    QString prefix = NightlyRuntime::sharedPrefix();
    if (const int at = args.indexOf("--prefix"); at >= 0 && at + 1 < args.size()) {
        args.removeAt(at);
        prefix = QDir::cleanPath(args.takeAt(at));
    }
    const QString dataRoot = LauncherDiscovery::dataRoot();
    const QString id = args.value(0), dir = dataRoot + "/runtimes/" + id, launcher = NightlyRuntime::launcherPath(dir);
    if (args.size() != 1 || id.isEmpty() || NightlyRuntime::id(launcher) != id) return finish(json, 2, "invalid-input", kUseUsage, {}, out, err);
    const auto refuse = [&](const QString &why) { return finish(json, 3, "refused", why, {}, out, err); };
    if (const QString broken = NightlyRuntime::error(launcher); !broken.isEmpty()) return refuse(broken);
    // One at a time: two could otherwise initialize one new prefix with different nightlies.
    QString why;
    bool busy = false;
    const SafeFs::Fd lock(SafeFs::lockFile(dataRoot, "runtimes/.use.lock", 0700, &why, &busy));
    if (lock.fd < 0) return refuse(busy ? "Another `nightly use` is running. Try again when it has finished." : why);
    const QSettings settings("cristim", "darling-launcher");
    // The GUI does not switch away from a prefix it has processes in, and nothing is initialized under a running one.
    QString current = settings.value("prefix").toString();
    if (current.isEmpty()) current = LauncherDiscovery::managedPrefix(dataRoot);
    for (const QString &used : {current, prefix}) {
        if (!PrefixState::runningOrStarting(used, PrefixState::systemProcFs(), &why)) continue;
        const QString saved = used == current ? settings.value("darling").toString() : QString();
        return refuse("The prefix " + used + " is running or starting: " + why + ". Stop it first: " + stopCommand(used, saved.isEmpty() ? launcher : saved));
    }
    if (const QString unusable = PrefixInit::prefixError(prefix, settings.value("volume").toString()); !unusable.isEmpty()) return refuse(unusable);
    const QString installRoot = NightlyRuntime::installRoot(dir);
    PrefixInit task({launcher, installRoot, prefix});
    QEventLoop loop;
    bool ok = false, started = false;
    QString message;
    QObject::connect(&task, &PrefixInit::progress, &loop, [&](const QString &text) {
        started = true;
        if (!json) err << text << Qt::endl;
    });
    QObject::connect(&task, &PrefixInit::finished, &loop, [&](bool success, const QString &text) {
        ok = success;
        message = text;
        loop.quit();
    });
    // Ctrl-C cancels, so that the prefix is shut down before this ends.
    stopRequested = 0;
    const auto interrupt = [](int) { stopRequested = 1; };
    const auto previousInt = std::signal(SIGINT, interrupt), previousTerm = std::signal(SIGTERM, interrupt);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] { if (stopRequested) task.cancel(); });
    poll.start(100);
    QObject::connect(&task, &PrefixInit::checking, &loop, [&](const QString &text) { if (!json) err << text << Qt::endl; });
    task.start();
    if (task.isRunning()) loop.exec();
    std::signal(SIGINT, previousInt);
    std::signal(SIGTERM, previousTerm);
    if (!ok) return finish(json, 3, started ? "init-failed" : "refused", message, {}, out, err);
    if (!NightlyRuntime::saveSelection(launcher, installRoot, prefix))
        return finish(json, 4, "not-saved", "The prefix " + prefix + " is ready, but the launcher settings cannot be written.", {}, out, err);
    const QString stop = stopCommand(prefix, launcher);
    if (!json) out << "Selected " << id << " (unsigned) with the prefix " << prefix << "\nStop it with: " << stop << '\n';
    return finish(json, 0, {}, {}, {{"id", id}, {"prefix", prefix}, {"launcher", launcher}, {"stop", stop}}, out, err);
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
        {"use", useVerb, kUseUsage},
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
