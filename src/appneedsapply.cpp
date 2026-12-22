// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneedsapply.h"
#include "core.h"
#include "imagesource.h"
#include "macho.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStorageInfo>

namespace AppNeeds {
QString needsStore() { return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/darling-launcher/needs"; }

namespace {
using LauncherCore::fail;
using FrameworkResources::Plan;
constexpr qint64 kMaxRecordBytes = 1 << 20;

struct Record {
    QString executable, volume;
    QStringList agreed, frameworks;
    qint64 bytes = 0; // imported so far
};

// The finding a stored token stands for. The names are checked again: a file is not the user.
bool finding(const QString &token, Finding *out) {
    const QString kind = token.section(':', 0, 0), name = token.section(':', 1);
    static const QRegularExpression framework("^[A-Za-z0-9_]+$");
    if (kind == "library" && Libraries::validInstallName(name, nullptr)) *out = {Finding::Library, name, {}, "image not found", false, "agreed before"};
    else if (kind == "framework-resources" && framework.match(name).hasMatch()) *out = {Finding::Framework, name, {}, {}, false, "agreed before"};
    else if (kind == "data" && std::any_of(knownNeeds().cbegin(), knownNeeds().cend(), [&](const KnownNeed &n) { return n.resource.name == name; }))
        *out = {Finding::Data, name, {}, {}, false, "agreed before"};
    else return false;
    return true;
}
QString tokenOf(const Item &item) { return item.kind + ':' + item.name; }

bool loadRecord(const QString &store, const QString &file, Record *record, QString *error) {
    QByteArray bytes;
    bool exists = false;
    if (!SafeFs::readFile(store, file, kMaxRecordBytes, &bytes, &exists, error)) return false;
    if (!exists) return true;
    const QJsonObject o = QJsonDocument::fromJson(bytes).object();
    record->executable = o.value("executable_sha256").toString();
    record->volume = o.value("volume").toString();
    record->bytes = o.value("bytes").toInteger(-1);
    for (const auto &[key, list] : {std::pair("agreed", &record->agreed), std::pair("frameworks", &record->frameworks)}) {
        if (!o.value(key).isArray()) record->bytes = -1;
        for (const auto &value : o.value(key).toArray()) *list << value.toString();
    }
    Finding ignored;
    const bool named = std::all_of(record->agreed.cbegin(), record->agreed.cend(), [&](const QString &t) { return finding(t, &ignored); });
    if (o.value("version").toInt() != 1 || record->executable.isEmpty() || record->bytes < 0 || !named || record->agreed.size() > kMaxAgreed)
        return fail(error, "The stored agreements are damaged; move the file aside to be asked again: " + store + '/' + file);
    return true;
}

bool saveRecord(const QString &store, const QString &file, const Request &r, const Record &record, QString *error) {
    const QJsonObject o{{"version", 1}, {"prefix", r.prefix}, {"app", r.app}, {"executable_sha256", record.executable}, {"volume", record.volume},
                        {"bytes", record.bytes}, {"agreed", QJsonArray::fromStringList(record.agreed)},
                        {"frameworks", QJsonArray::fromStringList(record.frameworks)}};
    return SafeFs::writeFile(store, file, QJsonDocument(o).toJson(), 0600, 0700, true, error);
}

// What importing one item copies: framework resources or data (`plan`) and, for a library, its file.
struct Work {
    Plan plan;
    QString library, framework; // library: path below the volume
    qint64 librarySize = 0;
    // All that is written: a library is stored twice, the launcher keeps its own copy of the image.
    qint64 copies() const { return library.isEmpty() ? 0 : 2 * FrameworkResources::onDiskBytes(librarySize); }
    qint64 bytes() const { return (plan.files + plan.symlinks > 0 ? qint64(plan.bytes) : 0) + copies(); }
};

// The top level framework an install name is inside, or empty.
QString frameworkOf(const QString &installName) {
    static const QRegularExpression top(R"(^/System/Library/(?:Private)?Frameworks/([^/]+)\.framework/)");
    return top.match(installName).captured(1);
}

bool prepare(const Request &r, const Item &item, Work *work, QString *error) {
    QString name = item.name;
    if (item.kind == "data") {
        for (const KnownNeed &need : knownNeeds())
            if (need.resource.name == name && !SystemResources::buildPlan(r.volume, r.prefix, &work->plan, error, {}, {need.resource})) return false;
    } else {
        if (item.kind == "library") {
            work->library = volumeLibrary(r.volume, item.name);
            if (work->library.isEmpty()) return fail(error, "No file for " + item.name + " in a system library folder of the volume");
            work->librarySize = QFileInfo(r.volume + '/' + work->library).size();
            name = frameworkOf(item.name); // the resources of the library's framework come with it
            if (name.isEmpty()
                || (!QFileInfo(r.volume + "/System/Library/Frameworks/" + name + ".framework").isDir()
                    && !QFileInfo(r.volume + "/System/Library/PrivateFrameworks/" + name + ".framework").isDir())) return true;
        }
        work->framework = name;
        if (!FrameworkResources::buildPlan(r.volume, r.prefix, &work->plan, error, {}, {name})) return false;
    }
    FrameworkResources::excludeRuntime(&work->plan, r.runtimeTree);
    return true;
}

// Resources first and the library last: the item counts as present only once the library is there. Everything that
// can refuse the library is asked before anything is copied.
bool import(const ApplyRequest &request, const Request &r, const Item &item, const Work &work, qint64 *copied, QString *error) {
    LibrariesFile libraries;
    QByteArray bytes;
    if (!work.library.isEmpty()) {
        if (!Libraries::load(r.prefix, &libraries, error)) return false;
        if (!libraries.enabled) return fail(error, "Library imports are switched off for this prefix (libraries.json enabled=false)");
        for (const LibraryRecord &entry : std::as_const(libraries.libraries))
            if (entry.installName == item.name && !entry.enabled)
                return fail(error, "This import was switched off (libs disable); it is not switched on again from here");
        bool exists = false;
        if (!SafeFs::readFile(r.volume, work.library, request.options.maxImageBytes, &bytes, &exists, error)) return false;
        if (!exists || !MachO::hasMachOMagic(bytes.left(8))) return fail(error, "Not a Mach-O library on the volume: /" + work.library);
    }
    const qint64 free = request.freeBytes ? request.freeBytes(r.prefix) : QStorageInfo(r.prefix).bytesAvailable();
    if (free < work.bytes() + Plan::kReserveBytes)
        return fail(error, "Not enough free space: " + FrameworkResources::formatBytes(quint64(work.bytes())) + " and a 512 MiB reserve are needed");
    if (work.plan.files + work.plan.symlinks > 0) {
        FrameworkResources::Result result;
        const bool ok = FrameworkResources::applyPlan(r.volume, r.prefix, r.runtimeTree, work.plan, &result, error);
        *copied += ok ? qint64(work.plan.bytes) : qint64(result.bytes);
        if (!ok) return false;
    }
    if (work.library.isEmpty()) return true;
    const LibrarySource source{"volume", {}, {}, ImageSources::sha256Hex(bytes)};
    if (!importImage(r.prefix, r.runtimeTree, item.name, bytes, source, false, error, request.options)) return false;
    *copied += work.copies();
    return true;
}

// A library that is in place but was never recorded: an import of it was cut short.
bool interrupted(const ApplyRequest &request, const Request &r, const Item &item) {
    if (item.kind != "library" || item.status != "present") return false;
    LibrariesFile libraries;
    UpperState state;
    const LibraryRecord *record = nullptr;
    if (!Libraries::load(r.prefix, &libraries, nullptr)) return false;
    for (const LibraryRecord &entry : std::as_const(libraries.libraries))
        if (entry.installName == item.name) record = &entry;
    return upperFileState(r.prefix, item.name, record, request.options.maxImageBytes, &state, nullptr) && state.interrupted;
}
}

bool apply(const ApplyRequest &request, ApplyReport *out, QString *code, QString *error) {
    *out = {};
    const auto failed = [&](const char *what, const QString &message) {
        *code = what;
        *error = printable(message, 1000);
        return false;
    };
    Request r = request.need;
    r.earlier.clear();
    if (!QFileInfo(r.prefix).isDir()) return failed("bad-prefix", "Select an existing prefix directory: " + r.prefix);
    r.prefix = QFileInfo(r.prefix).canonicalFilePath();
    const QString bundle = QFileInfo(QDir(r.prefix).filePath(r.app)).canonicalFilePath();
    const QString binary = bundle.isEmpty() ? QString() : LauncherCore::bundleExecutable(bundle);
    QFile executable(binary);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (binary.isEmpty() || !executable.open(QIODevice::ReadOnly) || !hash.addData(&executable))
        return failed("missing-binary", "The app has no readable executable named by its Info.plist: " + r.app);
    out->executable = QString::fromLatin1(hash.result().toHex());
    if (!request.agree.isEmpty() && request.executable != out->executable)
        return failed("executable-changed", "The app's executable is not the one that was shown; look at the list again. Nothing was agreed.");

    QString why;
    const QString key = QString::fromLatin1(QCryptographicHash::hash((r.prefix + QChar(0) + bundle).toUtf8(), QCryptographicHash::Sha256).toHex());
    const QString file = key + ".json";
    if (!request.listOnly && !QDir().mkpath(request.store)) return failed("bad-store", "Cannot create " + request.store);
    SafeFs::Fd lock(request.listOnly ? -1 : SafeFs::lockFile(request.store, key + ".lock", 0700, &why));
    if (!request.listOnly && lock.fd < 0) return failed("bad-store", why.isEmpty() ? QString("Another import for this app is running.") : why);
    Record record;
    if (QFileInfo(request.store).isDir() && !loadRecord(request.store, file, &record, &why)) return failed("bad-store", why);
    if (!record.executable.isEmpty() && record.executable != out->executable) {
        record = {QString(), record.volume, {}, record.frameworks, record.bytes}; // the caps are per app, not per build
        out->forgotten = true;
    }
    record.executable = out->executable;
    if (r.log.isEmpty() && record.agreed.isEmpty())
        return failed("no-needs", out->forgotten ? "The app's executable changed, so the old agreement no longer counts; pass a log of this version."
                                                 : "Nothing was agreed for this app yet; pass a log of one of its runs.");
    // A volume that was agreed on is not swapped for another one that happens to be mounted.
    if (r.volume.isEmpty()) r.volume = record.volume.isEmpty() ? request.mountedVolume : record.volume;
    if (!r.volume.isEmpty()) r.volume = QDir::cleanPath(QFileInfo(r.volume).absoluteFilePath());
    if (!request.agree.isEmpty() && !r.volume.isEmpty()) record.volume = r.volume; // a listing, mistyped or not, chooses nothing
    out->volume = r.volume;
    for (const QString &token : std::as_const(record.agreed)) {
        Finding f;
        finding(token, &f);
        r.earlier << f;
    }
    if (!check(r, &out->report, code, error)) return false;

    static const QStringList never{"runtime", "wrong_arch", "load_failed", "cache_only", "unmapped"};
    for (const QString &token : request.agree) {
        const bool asked = std::any_of(out->report.items.cbegin(), out->report.items.cend(),
                                       [&](const Item &item) { return tokenOf(item) == token && !never.contains(item.status); });
        Finding ignored;
        if (!asked || !finding(token, &ignored)) return failed("not-asked", "Not something that can be imported for this app: " + token + ". Nothing was agreed.");
        if (!record.agreed.contains(token)) record.agreed << token;
    }
    if (record.agreed.size() > kMaxAgreed) return failed("bad-store", "Too many items agreed for this app.");
    out->agreed = record.agreed;
    // The agreement is kept before anything is copied, so a refusal or a failure leaves it pending.
    if (!request.listOnly && !record.agreed.isEmpty() && !saveRecord(request.store, file, r, record, &why)) return failed("bad-store", why);

    QList<Item> work;
    for (const Item &item : std::as_const(out->report.items))
        if (!request.listOnly && record.agreed.contains(tokenOf(item)) && (item.status == "available" || (out->report.volumeAvailable && interrupted(request, r, item))))
            work << item;
    if (!work.isEmpty() && PrefixState::prefixRunning(r.prefix, PrefixState::systemProcFs(), &why))
        return failed("prefix-running", "Refusing to change a prefix that may be running: " + why
                                            + ". Stop everything in it first (darling shutdown with DPREFIX set to it); what you agreed to stays pending.");

    QMap<QString, std::pair<QString, QString>> outcome; // token -> status (empty: imported), detail
    for (const Item &item : std::as_const(work)) {
        Work todo;
        why.clear();
        if (!prepare(r, item, &todo, &why)) { outcome[tokenOf(item)] = {"failed", why}; continue; }
        const bool another = !todo.framework.isEmpty() && !record.frameworks.contains(todo.framework);
        if (!request.overLimit && (record.bytes + todo.bytes() > kMaxImportBytes || (another && record.frameworks.size() >= kMaxImportFrameworks))) {
            outcome[tokenOf(item)] = {"over_limit", "over the limit per app (1 GiB, 16 frameworks); needs " + FrameworkResources::formatBytes(quint64(todo.bytes()))};
            continue;
        }
        if (another) record.frameworks << todo.framework;
        const bool ok = import(request, r, item, todo, &record.bytes, &why);
        outcome[tokenOf(item)] = {ok ? QString() : QString("failed"), why};
        if (!saveRecord(request.store, file, r, record, &why)) return failed("bad-store", why);
    }
    if (!work.isEmpty() && !check(r, &out->report, code, error)) return false;

    for (Item &item : out->report.items) {
        const QString token = tokenOf(item);
        if (const auto it = outcome.constFind(token); it != outcome.cend()) {
            if (!it->first.isEmpty()) { item.status = it->first; item.detail = it->second; }
            else item.detail = item.status == "present" ? QString("imported") : "imported, still reported: " + item.detail;
        }
        if (item.status == "volume_unavailable" && !r.volume.isEmpty()) item.detail += ": " + r.volume;
        item.detail = printable(item.detail, 1000); // errors quote files the guest can write
        Finding ignored;
        if (!record.agreed.contains(token) && (item.status == "available" || item.status == "volume_unavailable") && finding(token, &ignored)) {
            Work todo;
            const bool known = item.status == "available" && prepare(r, item, &todo, &why);
            QString resources = item.kind == "library" ? frameworkOf(item.name) : QString();
            if (known && todo.plan.files + todo.plan.symlinks == 0) resources.clear();
            out->offers << Offer{token, known ? todo.bytes() : -1, resources};
        }
    }
    return true;
}
}
