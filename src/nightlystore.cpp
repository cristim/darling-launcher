// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlystore.h"
#include "discovery.h"
#include "nightliescli.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace NightlyStore;
const char *const kMarker = ".launcher-removing"; // holds the id; deleted last
const QRegularExpression kId(QStringLiteral(R"(\Anightly-(\d{8})-([0-9a-f]{10})\z)"));

QString gib(qint64 bytes) { return bytes < 0 ? QStringLiteral("unknown size") : QString::number(double(bytes) / double(qint64(1) << 30), 'f', 2) + " GiB"; }
bool within(const QString &path, const QString &dir) { return path == dir || path.startsWith(dir + "/"); }

// False only for a file that exists and cannot be read as a JSON object.
bool readObject(const QString &path, QJsonObject *object) {
    QFile f(path);
    if (!f.exists()) return true;
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QJsonDocument document = QJsonDocument::fromJson(f.readAll());
    *object = document.object();
    return document.isObject();
}

// names are entries of runtimes/ (a nightly, or its name while being removed); they need not exist.
QStringList realPaths(const QString &dataRoot, const QStringList &names) {
    const QString runtimes = QFileInfo(dataRoot + "/runtimes").canonicalFilePath();
    QStringList result;
    for (const QString &name : names) result << runtimes + "/" + name;
    return result;
}

// For Unknown, *by says what could not be read; for Recorded it is the prefix, and *record the file that says so.
Hold hold(const QString &dataRoot, const QStringList &names, QString *by, QString *record = nullptr) {
    const auto unknown = [&](const QString &why) { *by = why; return Hold::Unknown; };
    QSettings settings("cristim", "darling-launcher");
    settings.sync();
    if (settings.status() != QSettings::NoError) return unknown("the launcher settings cannot be read.");
    const QStringList reals = realPaths(dataRoot, names);
    const auto inside = [&](const QJsonValue &value) {
        const QString path = value.toString();
        if (path.isEmpty()) return false;
        for (int i = 0; i < names.size(); ++i)
            if (within(QDir::cleanPath(path), dataRoot + "/runtimes/" + names[i]) || within(QFileInfo(path).canonicalFilePath(), reals[i])) return true;
        return false;
    };
    // Outside the data folder a missing or empty prefix may be an unmounted disk, whose record cannot be read.
    const auto unreachable = [&](const QString &prefix) {
        if (within(QDir::cleanPath(prefix), QDir::cleanPath(dataRoot))) return false;
        const QDir dir(prefix);
        return !dir.exists() || !dir.isReadable() || dir.isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    };
    if (inside(settings.value("darling").toString()) || inside(settings.value("runtimeRoot").toString())) return Hold::Selected;
    QSet<QString> recorded; // prefixes whose record names their runtime
    const QFileInfo records(dataRoot + "/prefix-records");
    if (records.exists() && !records.isReadable()) return unknown(records.filePath() + " cannot be read.");
    for (const QString &name : QDir(records.filePath()).entryList({"*.json"}, QDir::Files | QDir::Hidden)) {
        const QString file = records.filePath() + "/" + name;
        QJsonObject saved;
        const bool read = readObject(file, &saved);
        const QString prefix = saved.value("prefix").toString();
        if (!read || saved.value("launcher").toString().isEmpty())
            return unknown("the record " + file + " of the prefix '" + prefix + "' does not say which runtime it uses; delete that file to clear it.");
        if (inside(saved.value("launcher"))) {
            *by = prefix;
            if (record) *record = file;
            return Hold::Recorded;
        }
        recorded << QDir::cleanPath(prefix);
    }
    QString chosen = settings.value("prefix").toString();
    if (chosen.isEmpty()) chosen = LauncherDiscovery::managedPrefix(dataRoot);
    QStringList prefixes = QStringList{chosen} + settings.value("knownPrefixes").toStringList();
    for (const QString &name : QDir(dataRoot + "/prefixes").entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        prefixes << dataRoot + "/prefixes/" + name;
    for (const QString &prefix : prefixes) {
        if (unreachable(prefix)) {
            if (recorded.contains(QDir::cleanPath(prefix))) continue;
            return unknown("the prefix " + prefix + " cannot be reached and no record says which runtime it uses. Reconnect it, or remove it from the saved prefixes.");
        }
        QJsonObject built;
        if (!readObject(prefix + "/.darling-launcher/build-provenance.json", &built)) return unknown("the build record of " + prefix + " cannot be read.");
        if (!inside(built.value("launcher")) && !inside(built.value("runtime_install_root"))) continue;
        *by = prefix;
        return prefix == chosen ? Hold::Selected : Hold::Recorded;
    }
    // Pins of a prefix update (its rollback and open-update runtimes) are to be checked here.
    return Hold::None;
}

// An executable below one of the real paths makes it running.
Running running(const QStringList &reals, const QString &procRoot) {
    // hidepid would hide the processes we need to see
    if (!QFileInfo::exists(procRoot + "/1")) return Running::Unknown;
    const auto below = [&](const QString &path) {
        for (const QString &real : reals)
            if (within(path, real)) return true;
        return false;
    };
    Running result = Running::No;
    for (const QString &pid : QDir(procRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (pid.toLongLong() <= 0) continue;
        const QString proc = procRoot + "/" + pid;
        char buf[4096];
        const ssize_t n = ::readlink(QFile::encodeName(proc + "/exe").constData(), buf, sizeof(buf));
        if (n >= 0) {
            if (below(QFile::decodeName(QByteArray(buf, int(n))))) return Running::Yes;
            continue;
        }
        if (errno == ENOENT || errno == ESRCH) continue;
        // Another user's or a setuid process: only one that could be Darling leaves the answer open.
        QFile cmdline(proc + "/cmdline"), comm(proc + "/comm");
        bool mentions = false;
        if (cmdline.open(QIODevice::ReadOnly))
            for (const QByteArray &arg : cmdline.readAll().split('\0')) mentions |= below(QFile::decodeName(arg));
        if (!comm.open(QIODevice::ReadOnly)) {
            if (QFileInfo::exists(proc)) result = Running::Unknown;
            continue;
        }
        const QByteArray name = comm.readAll().trimmed();
        if (mentions || name == "darling" || name == "darlingserver" || name == "mldr") result = Running::Unknown;
    }
    return result;
}

// The receipt must be the one the installer wrote for this id.
bool hasReceipt(const QString &dir, const QRegularExpressionMatch &id) {
    QByteArray data;
    bool exists = false;
    QString ignored;
    if (!SafeFs::readFile(dir, "nightly-receipt.json", 1 << 20, &data, &exists, &ignored) || !exists) return false;
    const QJsonObject receipt = QJsonDocument::fromJson(data).object();
    return receipt.value("date").toString() == id.captured(1) && receipt.value("commit").toString() == id.captured(2);
}

qint64 diskUsage(const QString &dir) {
    SafeFs::Fd fd(::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st;
    qint64 bytes = 0;
    QString ignored;
    return fd.fd >= 0 && ::fstat(fd.fd, &st) == 0 && SafeFs::walkTree(fd.fd, st.st_dev, false, &bytes, &ignored) ? bytes : -1;
}

// A bind mount of the same filesystem keeps st_dev, so the walk alone would cross it.
bool noMounts(const QString &dir, const QString &procRoot, QString *error) {
    QFile f(procRoot + "/self/mountinfo");
    if (!f.open(QIODevice::ReadOnly)) { *error = "Cannot read the mount table."; return false; }
    const QString real = QFileInfo(dir).canonicalFilePath();
    for (const QByteArray &line : f.readAll().split('\n')) {
        QByteArray point = line.split(' ').value(4);
        point.replace("\\040", " ").replace("\\011", "\t").replace("\\012", "\n").replace("\\134", "\\");
        if (within(QFile::decodeName(point), real)) { *error = "Something is mounted at " + QFile::decodeName(point) + "."; return false; }
    }
    return true;
}

// Why the runtime known by these names must stay, or empty.
QString inUse(const QString &dataRoot, const QString &id, const QStringList &names, const QString &procRoot) {
    QString by, record;
    switch (hold(dataRoot, names, &by, &record)) {
    case Hold::Selected: return id + " is the selected runtime. Select another one first.";
    case Hold::Recorded:
        // A missing folder is no proof that the prefix is gone (renamed, disk away), so only the user lets go of it.
        return id + " is recorded for the prefix " + by + "." + (record.isEmpty() ? QString() : " If that prefix is gone for good, delete " + record + ".");
    case Hold::Unknown: return "Cannot tell whether a prefix uses " + id + ": " + by;
    case Hold::None: break;
    }
    const Running state = running(realPaths(dataRoot, names), procRoot);
    if (state == Running::Yes) return "A process is running from " + id + ". Stop it first.";
    return state == Running::Unknown ? "Cannot tell whether a process is using " + id + "." : QString();
}

QString holdName(Hold hold) { return hold == Hold::Selected ? "selected" : hold == Hold::Recorded ? "recorded" : hold == Hold::Unknown ? "unknown" : "-"; }
QString runningName(Running state) { return state == Running::Yes ? "running" : state == Running::Unknown ? "unknown" : "-"; }
}

namespace NightlyStore {
QStringList ids(const QString &dataRoot) {
    const QDir root(dataRoot + "/runtimes");
    QStringList result;
    for (const QString &id : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name)) {
        const auto match = kId.match(id);
        if (match.hasMatch() && hasReceipt(root.filePath(id), match)) result << id;
    }
    return result;
}

QList<Installed> installed(const QString &dataRoot, const QString &procRoot) {
    QList<Installed> result;
    const QDir root(dataRoot + "/runtimes");
    for (const QString &id : ids(dataRoot)) {
        const auto match = kId.match(id);
        const QString dir = root.filePath(id);
        QString by;
        result << Installed{id, match.captured(2), QDate::fromString(match.captured(1), "yyyyMMdd"), diskUsage(dir),
                            hold(dataRoot, {id}, &by), running(realPaths(dataRoot, {id}), procRoot)};
    }
    return result;
}

QString limitError(const QString &dataRoot, const QString &procRoot) {
    const QList<Installed> all = installed(dataRoot, procRoot);
    if (all.size() < kLimit) return {};
    QStringList candidates;
    for (const Installed &item : all)
        if (item.hold == Hold::None && item.running == Running::No) candidates << item.id + " (" + gib(item.bytes) + ")";
    return QString("%1 nightlies are installed (limit %2). ").arg(all.size()).arg(kLimit)
           + (candidates.isEmpty() ? "All of them are selected, recorded for a prefix or may be running."
                                   : "Remove one first with 'darling-launcher nightly remove <id> --yes': " + candidates.join(", "));
}

QString publish(const QString &dataRoot, const QString &staging, const QString &id, const QString &procRoot) {
    if (!kId.match(id).hasMatch()) return "Not a nightly id: " + id;
    const QString runtimes = dataRoot + "/runtimes";
    SafeFs::Fd lock(::open(QFile::encodeName(runtimes + "/.store.lock").constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (lock.fd < 0 || ::flock(lock.fd, LOCK_EX) != 0) return "Cannot lock the runtimes folder: " + QString::fromLocal8Bit(strerror(errno));
    const QString full = limitError(dataRoot, procRoot);
    if (!full.isEmpty()) return full;
    if (::renameat2(AT_FDCWD, QFile::encodeName(staging).constData(), AT_FDCWD, QFile::encodeName(runtimes + "/" + id).constData(), RENAME_NOREPLACE) != 0)
        return "Cannot move " + staging + " into place: " + QString::fromLocal8Bit(strerror(errno));
    return {};
}

bool remove(const QString &dataRoot, const QString &id, bool confirmed, QString *report, QString *error,
            const QString &procRoot, const Hooks &hooks) {
    const auto refuse = [&](const QString &why) { *error = why; return false; };
    const auto match = kId.match(id);
    if (!match.hasMatch()) return refuse("Not a nightly id: " + id);
    const QString runtimes = dataRoot + "/runtimes", dir = runtimes + "/" + id;
    const QFileInfo info(dir);
    if (info.isSymLink() || !info.isDir()) return refuse(dir + " is not a plain folder.");
    if (!hasReceipt(dir, match)) return refuse(dir + " has no receipt matching its name, so it is not removed.");
    // The installer's lock: no install or other removal runs meanwhile.
    SafeFs::Fd lock(SafeFs::lockFile(dataRoot, "runtimes/.archive.lock", 0700, error));
    if (lock.fd < 0) return false;
    SafeFs::Fd root(::open(QFile::encodeName(runtimes).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    SafeFs::Fd tree(root.fd < 0 ? -1 : ::openat(root.fd, id.toLatin1().constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st;
    if (tree.fd < 0 || ::fstat(root.fd, &st) != 0) return refuse("Cannot open " + dir + ".");
    QString why = inUse(dataRoot, id, {id}, procRoot);
    if (!why.isEmpty()) return refuse(why);
    qint64 bytes = 0;
    if (!noMounts(dir, procRoot, error) || !SafeFs::walkTree(tree.fd, st.st_dev, false, &bytes, error)) return false;
    const QString what = dir + " (" + gib(bytes) + ")";
    if (!confirmed) return refuse("Confirm with --yes to delete " + what + ". Prefixes are kept.");
    SafeFs::Fd marker(::openat(tree.fd, kMarker, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (marker.fd < 0 || ::write(marker.fd, id.toLatin1().constData(), size_t(id.size())) != id.size() || ::fsync(marker.fd) != 0)
        return refuse("Cannot write the removal marker in " + dir + ".");
    // Out of the way first, so no new start finds it; then look again for one that came before the rename.
    const QString trash = ".trash-" + id + "-" + QString::number(QRandomGenerator::system()->generate64(), 16);
    const QByteArray from = id.toLatin1(), to = trash.toLatin1();
    if (::renameat2(root.fd, from.constData(), root.fd, to.constData(), RENAME_NOREPLACE) != 0) {
        ::unlinkat(tree.fd, kMarker, 0);
        return refuse("Cannot rename " + dir + ": " + QString::fromLocal8Bit(strerror(errno)));
    }
    ::fsync(root.fd);
    if (hooks.afterRename) hooks.afterRename(runtimes + "/" + trash);
    why = inUse(dataRoot, id, {id, trash}, procRoot);
    if (!why.isEmpty()) {
        // Back first: a crash in between leaves an installed runtime with a marker that nothing reads there (the next removal
        // rewrites it). If it cannot go back, the marker stays so that sweep() finishes once it is unused.
        if (::renameat2(root.fd, to.constData(), root.fd, from.constData(), RENAME_NOREPLACE) != 0) return refuse(why + " It is left in " + runtimes + "/" + trash);
        if (hooks.afterRestore) hooks.afterRestore();
        ::unlinkat(tree.fd, kMarker, 0);
        return refuse(why);
    }
    if (!SafeFs::removeTree(root.fd, to.constData(), error, kMarker)) return refuse(*error + ". What is left is in " + runtimes + "/" + trash);
    *report = "Deleted " + what + ". Prefixes are kept.";
    return true;
}

QString sweep(const QString &dataRoot, const QString &procRoot) {
    static const QRegularExpression name(QStringLiteral(R"(\A\.trash-(nightly-\d{8}-[0-9a-f]{10})-[0-9a-f]+\z)"));
    const QString runtimes = dataRoot + "/runtimes";
    const QStringList left = QDir(runtimes).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks).filter(name);
    if (left.isEmpty()) return {};
    QString error;
    SafeFs::Fd lock(SafeFs::lockFile(dataRoot, "runtimes/.archive.lock", 0700, &error));
    SafeFs::Fd root(::open(QFile::encodeName(runtimes).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (lock.fd < 0 || root.fd < 0) return error.isEmpty() ? "Cannot open " + runtimes : error;
    QStringList problems;
    for (const QString &entry : left) {
        const QString id = name.match(entry).captured(1), dir = runtimes + "/" + entry;
        QByteArray marker;
        bool exists = false;
        QString why;
        // A crash after the marker went leaves an empty folder; rmdir cannot take anything else with it.
        if (::unlinkat(root.fd, entry.toLatin1().constData(), AT_REMOVEDIR) == 0) continue;
        if (!SafeFs::readFile(dir, kMarker, 100, &marker, &exists, &why) || marker != id.toLatin1()) why = "it has no valid removal marker";
        // The old path counts too, unless the same nightly was installed again.
        else why = inUse(dataRoot, id, QFileInfo::exists(runtimes + "/" + id) ? QStringList{entry} : QStringList{entry, id}, procRoot);
        if (why.isEmpty() && noMounts(dir, procRoot, &why)) SafeFs::removeTree(root.fd, entry.toLatin1().constData(), &why, kMarker);
        if (!why.isEmpty()) problems << dir + " was not deleted: " + why;
    }
    return problems.join("; ");
}
}

int nightlyRemoveVerb(const QStringList &args, QTextStream &out, QTextStream &err) {
    const bool json = args.contains("--json"), yes = args.contains("--yes");
    QStringList ids = args;
    ids.removeOne("--json");
    ids.removeOne("--yes");
    if (ids.size() != 1 || ids.first().startsWith('-'))
        return NightlyCli::finish(json, 2, "invalid-input", "usage: darling-launcher nightly remove <id> --yes [--json]", {}, out, err);
    const QString dataRoot = LauncherDiscovery::dataRoot(), leftover = sweep(dataRoot);
    if (!leftover.isEmpty()) err << "warning: " << leftover << Qt::endl;
    QString report, error;
    if (!NightlyStore::remove(dataRoot, ids.first(), yes, &report, &error)) return NightlyCli::finish(json, 3, "refused", error, {}, out, err);
    if (!json) out << report << '\n';
    return NightlyCli::finish(json, 0, {}, {}, {{"report", report}}, out, err);
}

int nightlyInstalledVerb(const QStringList &args, QTextStream &out, QTextStream &err) {
    const bool json = args.contains("--json");
    if (args.size() != (json ? 1 : 0))
        return NightlyCli::finish(json, 2, "invalid-input", "usage: darling-launcher nightly installed [--json]", {}, out, err);
    QJsonArray array;
    const QList<Installed> all = installed(LauncherDiscovery::dataRoot());
    for (const Installed &item : all) {
        if (json) array.append(QJsonObject{{"id", item.id}, {"date", item.date.toString(Qt::ISODate)}, {"sha", item.sha}, {"bytes", item.bytes},
                                           {"hold", holdName(item.hold)}, {"running", runningName(item.running)}});
        else out << item.id << '\t' << item.date.toString(Qt::ISODate) << '\t' << item.sha << '\t' << item.bytes << '\t'
                 << holdName(item.hold) << '\t' << runningName(item.running) << '\n';
    }
    if (!json && all.isEmpty()) out << "no nightlies installed\n";
    return NightlyCli::finish(json, 0, {}, {}, {{"nightlies", array}}, out, err);
}
