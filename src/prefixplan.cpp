// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixplan.h"
#include "core.h"
#include "discovery.h"
#include "libraries.h"
#include "nightlyruntime.h"
#include "prefixgate.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <cerrno>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <utility>

namespace {
// Darling or the launcher writes these again at every start.
const char *const kStartFiles[] = {"private/etc/passwd", "private/etc/master.passwd", "private/etc/group",
                                   "Library/Preferences/.GlobalPreferences.plist"};
// A start writes these over the shipped files: the certificate import (darling-hostcerts-import) and
// `darling-prefsd --push-once`, which removes the Compat one for a configured version below 11.
const char *const kCertPem = "private/etc/ssl/cert.pem";
const char *const kCompatPlist = "System/Library/CoreServices/SystemVersionCompat.plist";
const char *const kRewritten[] = {"System/Library/Security/Certificates.bundle/Contents/Resources/certsIndex.data",
                                  "System/Library/Security/Certificates.bundle/Contents/Resources/certsTable.data",
                                  "System/Library/CoreServices/SystemVersion.plist", kCompatPlist};
using Manifest::Entry;
using Manifest::Type;
// Every start empties this folder, and the system makes its sockets there, also where the runtime ships a link.
bool inRunFolder(const QByteArray &path) { return path.startsWith("private/var/run/"); }
bool fileOrLink(const Entry &e) { return e.type() == Type::File || e.type() == Type::Link; }
// Same type, mode and content. A file that was not hashed is the same as nothing.
bool same(const Entry &e, const PrefixPlan::Shipped &s) {
    if (e.mode != s.mode) return false;
    if (e.type() == Type::Directory) return true;
    const QByteArray content = e.type() == Type::Link ? e.target : e.sha256;
    return fileOrLink(e) && !content.isEmpty() && content == s.content;
}
bool whiteout(const Entry &e) { return (S_ISCHR(e.mode) && e.rdev == 0) || e.overlay.contains("whiteout"); }
bool startWritten(const Entry &e, const PrefixPlan::Runtime &from, const std::function<bool(const Entry &)> &generated) {
    if (inRunFolder(e.path)) return true;
    for (const char *name : kStartFiles)
        if (e.path == name) return true;
    if (whiteout(e)) return e.path == kCompatPlist;
    if (e.type() != Type::File) return false;
    // A copy of what the old runtime ships is stale like any other, so that the new one's file is what shows.
    const auto old = from.constFind(e.path);
    if (old != from.cend() && same(e, *old)) return false;
    // The import replaces a cert.pem that it wrote itself; an edited one would stay over the new runtime's.
    if (e.path == kCertPem) return generated && generated(e);
    for (const char *name : kRewritten)
        if (e.path == name) return true;
    return false;
}

using LauncherCore::fail;
using PrefixPlan::Runtime;
QString shown(const QByteArray &path) { return QString::fromLatin1(path.left(300).toPercentEncoding("/ ")); }

// What a start or an update of this prefix would be in the way of. The lock is only taken when a start has made it.
QString inUse(const PrefixPlan::Request &request, const QString &prefix) {
    const QString journal = PrefixGate::openJournal(prefix);
    if (!journal.isEmpty()) return "an update of this prefix did not finish, or its journal cannot be read: " + journal;
    QString why;
    const PrefixState::ProcFs &procFs = request.procFs ? *request.procFs : PrefixState::systemProcFs();
    if (PrefixState::runningOrStarting(prefix, procFs, &why))
        return "the prefix is running or starting: " + why + ". Stop everything in it first";
    return {};
}

// Modes of assembling the system files that an update does not handle, and marks of overlay features it must not meet.
QString unsupported(const PrefixPlan::Request &request, const QString &prefix) {
    if (qEnvironmentVariableIsSet("DARLING_NOOVERLAYFS") && qEnvironmentVariable("DARLING_NOOVERLAYFS") != "0")
        return "DARLING_NOOVERLAYFS forces the copy mode, which cannot be updated";
    QByteArray mode;
    bool exists = false;
    QString error;
    if (!SafeFs::readFile(prefix, ".darling-fsmode", 64, &mode, &exists, &error)) return ".darling-fsmode cannot be read: " + error;
    if (exists && mode.split('\n').first().trimmed() != "overlayfs")
        return ".darling-fsmode records " + shown(mode.split('\n').first()) + "; only a prefix on the kernel's overlayfs can be updated";
    for (const QString &work : {prefix + ".workdir", QDir::cleanPath(request.prefix) + ".workdir"}) {
        for (const QString &dir : {work, work + "/private"}) {
            struct stat st;
            if (::lstat(QFile::encodeName(dir).constData(), &st) != 0) {
                if (errno != ENOENT) return dir + " cannot be inspected";
            } else if (st.st_uid != request.uid) return dir + " is not owned by this user";
        }
        for (const QString &index : {work + "/index", work + "/private/index"}) {
            struct stat st;
            if (::lstat(QFile::encodeName(index).constData(), &st) == 0) return "the overlay index was used on this prefix: " + index;
            if (errno != ENOENT) return index + " cannot be inspected";
        }
    }
    struct statvfs space;
    if (::statvfs(QFile::encodeName(prefix).constData(), &space) != 0) return "the free space cannot be told";
    if (qint64(space.f_bavail) * qint64(space.f_frsize) < request.minFreeBytes)
        return "less than " + QString::number(request.minFreeBytes >> 20) + " MiB are free on the disk of the prefix";
    return {};
}

// Differs once the manifest of a nightly has been written again.
QByteArray manifestStamp(const QString &id) {
    struct stat st;
    if (::stat(QFile::encodeName(LauncherDiscovery::dataRoot() + "/runtimes/" + id + ".manifest").constData(), &st) != 0) return {};
    QByteArray stamp;
    for (const qint64 value : {qint64(st.st_ino), qint64(st.st_size), qint64(st.st_mtim.tv_sec), qint64(st.st_mtim.tv_nsec),
                               qint64(st.st_ctim.tv_sec), qint64(st.st_ctim.tv_nsec)})
        stamp += QByteArray::number(value) + ' ';
    return stamp;
}

// The shipped entries of an installed or formerly installed nightly. <recorded> is the digest the prefix record holds.
bool loadRuntime(const QString &id, const QByteArray &recorded, bool mustExist, Runtime *out, QString *error) {
    const QString runtimes = LauncherDiscovery::dataRoot() + "/runtimes", launcher = NightlyRuntime::launcherPath(runtimes + "/" + id);
    if (NightlyRuntime::id(launcher) != id) return fail(error, shown(id.toUtf8()) + " is not the id of a nightly");
    const bool installed = QFileInfo::exists(runtimes + "/" + id);
    if (mustExist) {
        const QString broken = installed ? NightlyRuntime::error(launcher) : "The nightly " + id + " is not installed";
        if (!broken.isEmpty()) return fail(error, broken);
    }
    QByteArray receipt;
    QString why;
    if (installed && !NightlyRuntime::manifestDigest(id, &receipt, &why)) return fail(error, id + ": " + why);
    if (!recorded.isEmpty() && !receipt.isEmpty() && recorded != receipt)
        return fail(error, id + " was installed anew with other files than the ones that last started this prefix");
    const QByteArray expected = receipt.isEmpty() ? recorded : receipt;
    if (expected.isEmpty() || !QFileInfo(runtimes + "/" + id + ".manifest").isFile())
        return fail(error, "There is no file manifest for " + id + ", so its files cannot be told from yours");
    if (installed) {
        const QString difference = Manifest::changes(runtimes + "/" + id + "/opt/darling/libexec/darling", runtimes, id + ".manifest", expected);
        if (!difference.isEmpty()) return fail(error, "The files of " + id + " cannot be relied on: " + difference);
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    const auto add = [&](const Manifest::Entry &e) {
        digest.addData(Manifest::shipped(e));
        out->insert(e.path, {e.mode, e.type() == Manifest::Type::Link ? e.target : e.sha256});
        return true;
    };
    if (!Manifest::load(runtimes, id + ".manifest", add, &why)) return fail(error, "The manifest of " + id + " cannot be read: " + why);
    if (digest.result().toHex() != expected) return fail(error, "The manifest of " + id + " does not describe what was installed");
    return true;
}

// What was imported, from catalog.json (apps and the window's library chain) and libraries.json. A damaged one stops the plan.
bool loadImports(const QString &prefix, PrefixPlan::Imports *imports, QString *error) {
    QByteArray data;
    bool exists = false;
    QString why;
    if (!SafeFs::readFile(prefix, ".darling-launcher/catalog.json", 4 << 20, &data, &exists, &why))
        return fail(error, "The list of imported apps cannot be read: " + why);
    static const QRegularExpression framework(R"((^|/)[^/]+\.framework(?=/|$))");
    const auto addLibrary = [&](const QString &installName) {
        const QString relative = installName.mid(1);
        const auto match = framework.match(relative);
        // An import copies a framework whole.
        imports->libraries << (match.hasMatch() ? relative.left(match.capturedEnd()) : relative).toUtf8();
    };
    const QJsonValue apps = QJsonDocument::fromJson(data).object().value("apps");
    if (exists && !apps.isArray()) return fail(error, "The list of imported apps is damaged");
    for (const QJsonValue &app : apps.toArray()) {
        const QString bundle = app.toObject().value("bundle").toString();
        if (!LauncherCore::confinedRelative(bundle)) return fail(error, "The list of imported apps is damaged");
        imports->apps << bundle.toUtf8();
        const QJsonValue chain = app.toObject().value("chain");
        if (!chain.isUndefined() && !chain.isArray()) return fail(error, "The list of imported apps is damaged");
        for (const QJsonValue &step : chain.toArray()) {
            const QString library = step.toObject().value("library").toString();
            if (!library.startsWith('/') || !LauncherCore::confinedRelative(library.mid(1)))
                return fail(error, "The list of imported apps is damaged");
            addLibrary(library);
        }
    }
    LibrariesFile libraries;
    if (!Libraries::load(prefix, &libraries, &why)) return fail(error, "The list of imported libraries cannot be read: " + why);
    for (const LibraryRecord &library : std::as_const(libraries.libraries)) addLibrary(library.installName);
    return true;
}
}

namespace PrefixPlan {
bool needsHash(const Entry &e, const Runtime &from, const Runtime &to) {
    const auto may = [&](const Runtime &runtime) {
        const auto at = runtime.constFind(e.path);
        return at != runtime.cend() && at->mode == e.mode;
    };
    return may(from) || may(to);
}

bool generatedCertPem(const QString &prefix, const Entry &e) {
    const QByteArray marker = "# Generated by darling-hostcerts-import from the host's certificate bundle.\n";
    QString error;
    const SafeFs::Fd file(SafeFs::openRead(prefix, QString::fromUtf8(e.path), nullptr, &error));
    if (file.fd < 0) return false;
    QByteArray head(marker.size(), '\0');
    if (!SafeFs::preadFull(file.fd, head.data(), head.size(), 0) || head != marker) return false;
    // After the read: a file that changed since the scan says nothing about the entry.
    const auto ns = [](const struct timespec &t) { return qint64(t.tv_sec) * 1000000000 + t.tv_nsec; };
    struct stat st;
    return ::fstat(file.fd, &st) == 0 && quint64(st.st_ino) == e.inode && st.st_size == e.size && ns(st.st_mtim) == e.mtimeNs
           && ns(st.st_ctim) == e.ctimeNs;
}

Table::Table(const Runtime &from, const Runtime &to, const Imports &imports, bool markersReadable, qint64 listLimit,
             std::function<bool(const Entry &)> generated)
    : from(from), to(to), imports(imports), markersReadable(markersReadable), listLimit(listLimit), generated(std::move(generated)) {}

bool Table::below(const QByteArray &path, const QList<QByteArray> &roots) const {
    for (const QByteArray &root : roots)
        if (path == root || path.startsWith(root + '/')) return true;
    return false;
}

void Table::put(Item item) {
    result.counts[int(item.rule)] += item.entries;
    if (item.markersUnknown) result.held += item.entries;
    if (!item.move && !item.blocking) result.keptCount += item.entries;
    if (item.blocking) result.blocking.append(item);
    else if (item.move) result.moves.append(item);
    else if (item.rule == Rule::VarTmp || item.rule == Rule::Directory || (item.rule == Rule::Import && !item.newShips)) return;
    else if (result.kept.size() < listLimit) result.kept.append(item);
    else ++result.keptOmitted;
}

void Table::add(Entry e) {
    ++result.scanned;
    if (!tree.isEmpty()) {
        if (e.path.startsWith(tree.first().path + '/')) {
            tree.append(std::move(e));
            if (tree.last().type() != Type::Directory) closeTree(false);
            return;
        }
        closeTree(true);
    }
    // Entries arrive parent first, so what is not above this one is finished.
    while (!opaque.isEmpty() && !e.path.startsWith(opaque.last() + '/')) opaque.removeLast();
    const auto now = to.constFind(e.path);
    if (e.type() == Type::Directory && now != to.cend() && !S_ISDIR(now->mode) && e.path != "var" && e.path != "tmp"
        && !inRunFolder(e.path) && opaque.isEmpty() && !below(e.path, imports.apps) && !below(e.path, imports.libraries)) {
        tree.append(std::move(e));
        return;
    }
    classify(e);
}

void Table::closeTree(bool directoryOnly) {
    const QVector<Entry> entries = std::exchange(tree, {});
    bool movable = directoryOnly;
    for (const Entry &e : entries) {
        // Only what the old runtime shipped: an import that is forgotten since, or the user, also leaves empty folders.
        const auto old = from.constFind(e.path);
        movable = movable && old != from.cend() && S_ISDIR(old->mode) && e.marker("opaque") != Manifest::Marker::Set
                  && !below(e.path, imports.apps) && !below(e.path, imports.libraries);
    }
    if (movable) {
        Item item{entries.first().path, Rule::EmptyTree, entries.first().mode};
        item.entries = entries.size();
        item.move = markersReadable;
        item.markersUnknown = item.blocking = !markersReadable;
        put(item);
        return;
    }
    put({entries.first().path, Rule::FilledDirectory, entries.first().mode, false, true});
    if (entries.first().marker("opaque") == Manifest::Marker::Set) opaque.append(entries.first().path);
    // What was held back is judged entry by entry, as any other.
    result.scanned -= entries.size() - 1;
    for (int i = 1; i < entries.size(); ++i) add(entries[i]);
}

void Table::classify(const Entry &e) {
    const auto old = from.constFind(e.path), now = to.constFind(e.path);
    const bool inOld = old != from.cend(), inNew = now != to.cend();
    const bool nowDirectory = inNew && S_ISDIR(now->mode), isDirectory = e.type() == Type::Directory;
    Item item{e.path, Rule::Unknown, e.mode};
    const auto decide = [&] {
        if (e.path == "var" || e.path == "tmp") return Rule::VarTmp;
        if (below(e.path, imports.apps) || below(e.path, imports.libraries)) {
            item.newShips = inNew;
            return Rule::Import;
        }
        if (fileOrLink(e) && inNew && same(e, *now)) return Rule::SameAsNew;
        if (!opaque.isEmpty()) return Rule::Opaque;
        if (startWritten(e, from, generated)) return Rule::LauncherFile;
        if (whiteout(e) && inNew) return Rule::Whiteout;
        // Trees that can move never reach this: see add().
        if (isDirectory) return inNew && !nowDirectory ? Rule::FilledDirectory : Rule::Directory;
        if (fileOrLink(e) && inOld && same(e, *old) && inNew && !nowDirectory) return Rule::Stale;
        if (fileOrLink(e) && nowDirectory) return Rule::HidesDirectory;
        if ((inOld || inNew) && !(inOld && same(e, *old))) return Rule::ChangedSystemFile;
        return Rule::Unknown;
    };
    item.rule = decide();
    item.blocking = item.rule == Rule::Whiteout || item.rule == Rule::FilledDirectory || item.rule == Rule::HidesDirectory
                    || item.rule == Rule::ChangedSystemFile;
    if (item.rule == Rule::Stale) {
        // The root of a prefix cannot be opaque; any directory in it can.
        item.move = markersReadable || !e.path.contains('/');
        item.markersUnknown = item.blocking = !item.move;
    }
    put(item);
    if (isDirectory && e.marker("opaque") == Manifest::Marker::Set) opaque.append(e.path);
}

Result Table::finish() {
    while (!tree.isEmpty()) closeTree(true);
    return std::move(result);
}

bool make(const Request &request, Plan *plan, QString *error) {
    *plan = {};
    const QString prefix = QFileInfo(request.prefix).canonicalFilePath();
    if (!QDir::isAbsolutePath(request.prefix) || prefix.isEmpty() || !PrefixState::initialized(prefix))
        return fail(error, "Not an initialized Darling prefix (give its absolute path): " + request.prefix);
    // Starts share the lock and writers hold it alone. Opening it for reading changes nothing; it is never made here.
    SafeFs::Fd lock;
    const QFileInfo lockFile(prefix + "/.darling-launcher/lock");
    if (lockFile.exists() || lockFile.isSymLink()) {
        lock.fd = SafeFs::openRead(prefix, ".darling-launcher/lock", nullptr, error);
        if (lock.fd < 0) return false;
        if (::flock(lock.fd, LOCK_SH | LOCK_NB) != 0) return fail(error, "The launcher is changing this prefix. Try again when it has finished");
    }
    for (const QString &refused : {inUse(request, prefix), unsupported(request, prefix)})
        if (!refused.isEmpty()) return fail(error, refused);

    const QJsonObject record = NightlyRuntime::record(prefix);
    const QString launcher = record.value("launcher").toString(), recorded = NightlyRuntime::id(launcher);
    if (recorded.isEmpty() && NightlyRuntime::hasRecord(prefix)) plan->record = launcher.isEmpty() ? "a damaged record" : launcher;
    if (recorded.isEmpty() && request.from.isEmpty())
        return fail(error, (plan->record.isEmpty() ? QString("Which nightly last started this prefix is not recorded")
                            : launcher.isEmpty() ? NightlyRuntime::recordProblem(prefix)
                            : "The record of this prefix names " + launcher + ", which is no nightly of this launcher")
                               + ". Name the nightly that last started it with --from");
    if (!recorded.isEmpty() && !request.from.isEmpty() && request.from != recorded)
        return fail(error, "This prefix records " + recorded + ", not the --from nightly");
    plan->from = recorded.isEmpty() ? request.from : recorded;
    plan->to = request.to;
    if (plan->from == plan->to) return fail(error, shown(plan->to.toUtf8()) + " last started this prefix: nothing to update");
    // Only the record of an installed nightly can vouch for this: --from says nothing about how the prefix ran before.
    plan->markersReadable = !recorded.isEmpty() && QFileInfo::exists(LauncherDiscovery::dataRoot() + "/runtimes/" + recorded)
                            && record.value("never_setuid").toBool();
    const QByteArray fromStamp = manifestStamp(plan->from), toStamp = manifestStamp(plan->to);
    Runtime from, to;
    const QByteArray digest = recorded.isEmpty() ? QByteArray() : record.value("runtime_manifest").toString().toLatin1();
    Imports imports;
    if (!loadRuntime(plan->from, digest, false, &from, error) || !loadRuntime(plan->to, {}, true, &to, error)
        || !loadImports(prefix, &imports, error))
        return false;

    Table table(from, to, imports, plan->markersReadable, request.listLimit,
                [&](const Manifest::Entry &e) { return generatedCertPem(prefix, e); });
    QString refused;
    Manifest::ScanOptions options;
    options.skip = [](const QByteArray &path) { return path == ".darling-launcher"; };
    options.wantHash = [&](const Manifest::Entry &e) { return needsHash(e, from, to); };
    const auto take = [&](const Manifest::Entry &e) {
        if (e.uid != request.uid) refused = "Not owned by this user: " + shown(e.path);
        else if (e.overlay.contains("redirect") || e.overlay.contains("metacopy"))
            refused = "An overlay feature was used that an update cannot handle: " + shown(e.path);
        else table.add(e);
        return refused.isEmpty();
    };
    // Verifying the nightlies takes long enough for a start.
    if (request.atScan) request.atScan(false);
    if (const QString now = inUse(request, prefix); !now.isEmpty()) return fail(error, now);
    QVector<Manifest::Problem> problems;
    QString why;
    if (!Manifest::scan(prefix, options, take, &problems, &why)) {
        if (!refused.isEmpty()) return fail(error, refused);
        if (problems.isEmpty()) return fail(error, why);
        return fail(error, QString("%1 entries of the prefix could not be read, first: %2: %3").arg(problems.size())
                               .arg(shown(problems.first().path), problems.first().reason));
    }
    if (request.atScan) request.atScan(true);
    // Nothing keeps a terminal from starting it, or an install from replacing a nightly, meanwhile.
    if (const QString now = inUse(request, prefix); !now.isEmpty()) return fail(error, now);
    if (manifestStamp(plan->from) != fromStamp || manifestStamp(plan->to) != toStamp)
        return fail(error, "A nightly was installed anew while the plan was made. Try again");
    plan->result = table.finish();
    return true;
}
}
