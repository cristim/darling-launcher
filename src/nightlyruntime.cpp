// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlyruntime.h"
#include "prefixgate.h"
#include "prefixstate.h"
#include "discovery.h"
#include "log.h"
#include "manifest.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QtConcurrentRun>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
const char *const kRoot = "/opt/darling";
const char *const kLauncher = "/opt/darling/bin/darling";
QString recordPath(const QString &prefix, const QString &data = LauncherDiscovery::dataRoot()) {
    const QString real = QFileInfo(prefix).canonicalFilePath();
    const QByteArray key = (real.isEmpty() ? QDir::cleanPath(prefix) : real).toUtf8();
    return data + "/prefix-records/" + QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex() + ".json";
}
// False with *error when there may be a record at <path> that cannot be read. A damaged one reads as {}.
bool readRecord(const QString &path, QJsonObject *record, bool *found, QString *error) {
    QFile file(path);
    *found = file.open(QIODevice::ReadOnly);
    if (*found) {
        *record = QJsonDocument::fromJson(file.readAll()).object();
        if (NightlyRuntime::recordReadHook()) NightlyRuntime::recordReadHook()();
        return true;
    }
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) != 0 && errno == ENOENT) {
        if (NightlyRuntime::recordReadHook()) NightlyRuntime::recordReadHook()();
        return true;
    }
    *error = "Cannot read the record " + path + ". Make it readable and try again";
    return false;
}
bool writeRecord(const QString &path, const QJsonObject &record, QString *error) {
    QSaveFile file(path);
    const QByteArray json = QJsonDocument(record).toJson();
    if (QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit()) return true;
    if (error) *error = "Cannot record which Darling runtime starts this prefix in " + path + ": " + file.errorString();
    return false;
}
// Whether a record leaves it possible that no setuid Darling ran the prefix. An older launcher wrote no never_setuid.
bool allowsNeverSetuid(const QJsonObject &record) {
    const QJsonValue held = record.value("never_setuid");
    return held.isUndefined() ? !NightlyRuntime::id(record.value("launcher").toString()).isEmpty() : held == QJsonValue(true);
}
// Only proof counts: a folder that cannot be looked at may hold a prefix.
bool absentOrEmpty(const QString &folder) {
    const QByteArray path = QFile::encodeName(folder);
    const SafeFs::Fd dir(::open(path.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir.fd >= 0) {
        QList<QByteArray> names;
        return SafeFs::listDir(dir.fd, &names) && names.isEmpty();
    }
    struct stat st;
    return ::lstat(path.constData(), &st) != 0 && errno == ENOENT;
}
// The launcher's record first; the Python tools may keep one of this prefix in their own data folder.
QStringList recordPaths(const QString &prefix) {
    QStringList paths{recordPath(prefix)};
    if (const QString tools = qEnvironmentVariable("DARLING_LAUNCHER_DATA_DIR"); QDir::isAbsolutePath(tools))
        paths << recordPath(prefix, QDir::cleanPath(tools));
    paths.removeDuplicates();
    return paths;
}
// Removing holds this lock exclusively and looks for records under it, so the nightly behind <launcher> is either
// recorded before that look or seen to be gone here.
bool lockStore(SafeFs::Fd &lock, const QString &launcher, QString *error) {
    lock.fd = ::open(QFile::encodeName(LauncherDiscovery::dataRoot() + "/runtimes/.archive.lock").constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    const QString broken = lock.fd < 0 || ::flock(lock.fd, LOCK_SH | LOCK_NB) != 0
        ? QString("A nightly is being removed, or the runtimes folder cannot be locked. Try again.") : NightlyRuntime::error(launcher);
    if (!broken.isEmpty() && error) *error = broken;
    return broken.isEmpty();
}
// Held over the reads and writes of records only, so that no writer overwrites what another wrote in between. The
// Python tools take it too. Always after .archive.lock.
bool lockRecords(SafeFs::Fd &lock, QString *error) {
    const QString path = LauncherDiscovery::dataRoot() + "/prefix-records/.lock";
    if (QDir().mkpath(QFileInfo(path).absolutePath()))
        lock.fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock.fd >= 0 && ::flock(lock.fd, LOCK_EX) == 0) return true;
    if (error) *error = "Cannot record which Darling runtime starts this prefix: cannot lock " + path;
    return false;
}
// Empty *receipt when the nightly has none, or is not installed.
bool readReceipt(const QString &nightly, QJsonObject *receipt, QString *error) {
    QByteArray data;
    bool exists = false;
    if (!SafeFs::readFile(LauncherDiscovery::dataRoot() + "/runtimes/" + nightly, "nightly-receipt.json", 1 << 20, &data, &exists, error)) return false;
    const QJsonDocument json = QJsonDocument::fromJson(data);
    if (exists && !json.isObject()) {
        *error = "nightly-receipt.json is damaged";
        return false;
    }
    *receipt = json.object();
    return true;
}
bool hashesByName(const QJsonValue &programs) {
    static const QRegularExpression sha256(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
    const QJsonObject byName = programs.toObject();
    for (const QJsonValue &value : byName)
        if (!sha256.match(value.toString()).hasMatch()) return false;
    return programs.isObject();
}
// The first difference, by name, between the programs the receipt lists and those there are, or why that cannot be told.
QString programChanges(const QString &runtimeDir, const QJsonObject &recorded, const std::atomic<bool> *cancel) {
    QJsonObject found;
    QString error;
    if (!NightlyRuntime::hashPrograms(runtimeDir, &found, &error, cancel)) return "the files cannot be checked: " + error;
    QStringList names = recorded.keys() + found.keys();
    names.sort();
    for (const QString &name : std::as_const(names)) {
        if (recorded.value(name) == found.value(name)) continue;
        return "opt/darling/bin/" + QString::fromLatin1(name.toUtf8().left(300).toPercentEncoding("/ +"))
               + (!recorded.contains(name) ? " was added" : !found.contains(name) ? " was removed" : " was changed");
    }
    return {};
}
}

namespace NightlyRuntime {
QString launcherPath(const QString &runtimeDir) { return runtimeDir + kLauncher; }
QString installRoot(const QString &runtimeDir) { return runtimeDir + kRoot; }
QString sharedPrefix() { return LauncherDiscovery::dataRoot() + "/prefixes/nightly"; }

QString id(const QString &launcher) {
    static const QRegularExpression layout(QStringLiteral(R"(\A/(nightly-\d{8}-[0-9a-f]{10})/opt/darling/bin/darling\z)"));
    const QString runtimes = LauncherDiscovery::dataRoot() + "/runtimes";
    // Both spellings: a deleted nightly has no canonical path, and a link may lead into one.
    const QList<QPair<QString, QString>> spellings{{QDir::cleanPath(launcher), QDir::cleanPath(runtimes)},
                                                   {QFileInfo(launcher).canonicalFilePath(), QFileInfo(runtimes).canonicalFilePath()}};
    for (const auto &[path, root] : spellings) {
        if (path.isEmpty() || root.isEmpty() || !path.startsWith(root + '/')) continue;
        const auto match = layout.match(path.mid(root.size()));
        if (match.hasMatch()) return match.captured(1);
    }
    return {};
}

QString error(const QString &launcher) {
    const QString nightly = id(launcher);
    if (nightly.isEmpty()) return {};
    const QString dir = LauncherDiscovery::dataRoot() + "/runtimes/" + nightly;
    const QString pick = QStringLiteral(" Install it again or pick another Darling runtime in Settings.");
    if (!QFileInfo(dir).isDir()) return "The selected Darling nightly " + nightly + " is not installed: " + dir + " does not exist." + pick;
    const QString broken = "The Darling nightly " + nightly + " is incomplete or damaged: ";
    const QString real = QFileInfo(dir).canonicalFilePath();
    for (const char *part : {"/opt/darling/libexec/darling/private/etc", kLauncher, "/opt/darling/bin/darlingserver"}) {
        if (QFileInfo(dir + part).canonicalFilePath() != real + part) return broken + dir + part + " is missing or is a link." + pick;
    }
    for (const char *part : {kLauncher, "/opt/darling/bin/darlingserver"}) {
        struct stat st;
        if (::lstat(QFile::encodeName(dir + part).constData(), &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR))
            return broken + dir + part + " is not an executable file." + pick;
        // A setuid or setgid bit would run it as root instead of rootless.
        if (st.st_mode & (S_ISUID | S_ISGID)) return broken + dir + part + " is setuid or setgid." + pick;
    }
    // Only a launcher that has `darling status` (darlinghq/darling cb1679e5c) may be run: an older one takes it for a
    // guest command. This field of its JSON is a string that only the newer binary holds.
    QFile binary(dir + kLauncher);
    if (!binary.open(QIODevice::ReadOnly) || !binary.read(16 << 20).contains("userns_allowed"))
        return "The Darling nightly " + nightly + " is too old: its launcher has no `darling status`, so it cannot be checked without running it. "
               "Use a nightly dated 2026-12-18 or later.";
    return {};
}

std::function<void()> &recordReadHook() {
    static std::function<void()> hook;
    return hook;
}

QString recordProblem(const QString &prefix) {
    const QString path = recordPath(prefix);
    QJsonObject found;
    bool exists = false;
    QString error;
    if (!readRecord(path, &found, &exists, &error)) return error;
    return exists && found.value("launcher").toString().isEmpty() ? "The record " + path + " is damaged" : QString();
}

QString PrefixUpdate::message(const QString &prefix) const {
    const QString problem = from == "unknown" ? recordProblem(prefix) : QString();
    return "Prefix needs update: " + prefix + " was last started by " + from + ", and the selected Darling runtime is " + to
           + ". Nothing was started. " + (from == "unknown" ? QString("Initialize") : "Select " + from + " again, or initialize") + " another, empty folder."
           + (problem.isEmpty() ? QString() : " " + problem + ".");
}

QJsonObject record(const QString &prefix) {
    QFile file(recordPath(prefix));
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}
QString recordedLauncher(const QString &prefix) { return record(prefix).value("launcher").toString(); }
bool hasRecord(const QString &prefix) { return QFileInfo::exists(recordPath(prefix)); }

bool manifestDigest(const QString &nightly, QByteArray *sha256, QString *error) {
    QJsonObject receipt;
    if (!readReceipt(nightly, &receipt, error)) return false;
    *sha256 = receipt.value("manifest_sha256").toString().toLatin1();
    return true;
}

bool hashPrograms(const QString &runtimeDir, QJsonObject *programs, QString *error, const std::atomic<bool> *cancel) {
    Manifest::ScanOptions options;
    options.cancel = cancel;
    options.skip = [](const QByteArray &path) { return path.contains('/'); };
    QVector<Manifest::Problem> problems;
    const auto take = [&](const Manifest::Entry &e) {
        programs->insert(QString::fromUtf8(e.path), QString::fromLatin1(e.sha256));
        return true;
    };
    return Manifest::scan(installRoot(runtimeDir) + "/bin", options, take, &problems, error);
}

PrefixUpdate prefixUpdate(const QString &launcher, const QString &prefix) {
    // A missing, empty or never initialized prefix has nothing to update, whatever is recorded.
    if (!PrefixState::initialized(prefix)) return {};
    const auto version = [](const QString &runtime) { return id(runtime).isEmpty() ? runtime : id(runtime); };
    const bool recorded = hasRecord(prefix);
    const QString last = recordedLauncher(prefix);
    if (!last.isEmpty())
        return last == launcher || (id(last).isEmpty() && id(launcher).isEmpty()) ? PrefixUpdate{} : PrefixUpdate{version(last), version(launcher)};
    // A damaged record is unknown too.
    if (recorded || !id(launcher).isEmpty()) return {"unknown", version(launcher)};
    return {};
}

bool saveSelection(const QString &launcher, const QString &installRoot, const QString &prefix) {
    QSettings settings("cristim", "darling-launcher");
    settings.setValue("prefix", prefix);
    settings.setValue("darling", launcher);
    settings.setValue("runtimeRoot", installRoot);
    settings.setValue("darlingAdopted", true);
    settings.sync();
    return settings.status() == QSettings::NoError;
}

bool recordRuntime(const QString &launcher, const QString &prefix, QString *error) {
    SafeFs::Fd lock;
    if (!id(launcher).isEmpty() && !lockStore(lock, launcher, error)) return false;
    QByteArray sha256;
    QString why;
    if (const QString nightly = id(launcher); !nightly.isEmpty() && !manifestDigest(nightly, &sha256, &why)) {
        if (error) *error = "Cannot record the file manifest of " + nightly + ": " + why;
        return false;
    }
    SafeFs::Fd records;
    if (!lockRecords(records, error)) return false;
    const QString path = recordPath(prefix);
    const QStringList paths = recordPaths(prefix);
    // Only nightlies are sure to run rootless, so only they leave no trusted.overlay.* marker, which the update plan
    // cannot read.
    bool setuid = id(launcher).isEmpty();
    QList<QJsonObject> held;
    for (const QString &at : std::as_const(paths)) {
        QJsonObject found;
        bool exists = false;
        QString unreadable;
        if (!readRecord(at, &found, &exists, &unreadable)) {
            if (error) *error = unreadable;
            return false;
        }
        if (exists && !allowsNeverSetuid(found)) setuid = true;
        held << found;
    }
    // What else the record holds stays; runtime_manifest goes with the runtime.
    QJsonObject record = held.first();
    if (!sha256.isEmpty()) record.insert("runtime_manifest", QString::fromLatin1(sha256));
    else if (record.value("launcher").toString() != launcher) record.remove("runtime_manifest");
    if (setuid) record.insert("never_setuid", false);
    else if (absentOrEmpty(prefix)) record.insert("never_setuid", true);
    // Left by an update that stopped before its journal, or kept for a prefix that was since made again.
    if (PrefixGate::openJournal(prefix).isEmpty()) record.remove("update_to");
    if (absentOrEmpty(prefix)) record.remove("rollback_runtime");
    record.insert("prefix", prefix);
    record.insert("launcher", launcher);
    // false reaches the other records first: when one cannot be written, nothing is started. A damaged one is left as it is.
    for (int i = 1; setuid && i < paths.size(); ++i) {
        if (held[i].isEmpty() || held[i].value("never_setuid") == QJsonValue(false)) continue;
        held[i].insert("never_setuid", false);
        if (!writeRecord(paths[i], held[i], error)) return false;
    }
    return writeRecord(path, record, error);
}

bool setPin(const QString &prefix, Pin pin, const QString &nightly, QString *error) {
    const auto fail = [error](const QString &why) {
        if (error) *error = why;
        return false;
    };
    const QString launcher = nightly.isEmpty() ? QString() : launcherPath(LauncherDiscovery::dataRoot() + "/runtimes/" + nightly);
    if (id(launcher) != nightly) return fail("Not a nightly id: " + nightly);
    SafeFs::Fd lock, records;
    if (!lockStore(lock, launcher, error) || !lockRecords(records, error)) return false;
    const QStringList paths = recordPaths(prefix);
    QList<QPair<QString, QJsonObject>> held;
    for (const QString &at : paths) {
        QJsonObject found;
        bool exists = false;
        QString unreadable;
        if (!readRecord(at, &found, &exists, &unreadable)) return fail(unreadable);
        if (!exists) continue;
        if (found.value("launcher").toString().isEmpty()) return fail("The record " + at + " is damaged");
        held << qMakePair(at, found);
    }
    if (!nightly.isEmpty()) {
        if (held.isEmpty() || held.first().first != paths.first()) return fail("There is no record " + paths.first() + " of the prefix " + prefix);
        const QString first = held.first().second.value("launcher").toString();
        for (const auto &[at, record] : std::as_const(held))
            if (record.value("launcher").toString() != first)
                return fail("The records of " + prefix + " disagree about the runtime that last started it: " + paths.first() + " says " + first
                            + ", " + at + " says " + record.value("launcher").toString() + ". Delete the one that is wrong, then try again.");
    }
    const QString key = pin == Pin::UpdateTo ? "update_to" : "rollback_runtime";
    for (auto &[at, record] : held) {
        if (nightly.isEmpty()) record.remove(key);
        else record.insert(key, nightly);
        if (!writeRecord(at, record, error)) return false;
    }
    return true;
}

QString changedFiles(const QString &launcher, const std::atomic<bool> *cancel) {
    const QString nightly = id(launcher);
    if (nightly.isEmpty()) return {};
    const QString runtimes = LauncherDiscovery::dataRoot() + "/runtimes";
    QJsonObject receipt;
    QString error;
    const QString refused = "Nothing was started: the files of the Darling nightly " + nightly;
    // Nothing of a changed nightly can be undone or removed while a prefix records it, but a new install can replace it.
    const QString wayOut = "move " + runtimes + "/" + nightly + " out of " + runtimes + " and install " + nightly
                           + " again. Your prefix and its record stay valid.";
    const bool read = readReceipt(nightly, &receipt, &error);
    const QJsonValue programs = receipt.value("programs");
    if (read && !programs.isUndefined() && !hashesByName(programs)) error = "nightly-receipt.json is damaged";
    if (!error.isEmpty()) return refused + " cannot be checked: " + error + ". To go on, " + wayOut;
    const QByteArray sha256 = receipt.value("manifest_sha256").toString().toLatin1();
    if (sha256.isEmpty())
        LauncherLog::write("runtime", nightly + " was installed without a file manifest, so a change to its files is not detected. Only a new install records one.");
    if (programs.isUndefined())
        LauncherLog::write("runtime", nightly + " was installed without hashes of its programs, so a change to them is not detected. Only a new install records them.");
    if (sha256.isEmpty() && programs.isUndefined()) return {};
    QElapsedTimer clock;
    clock.start();
    int rehashed = 0;
    QString difference;
    if (!sha256.isEmpty())
        difference = Manifest::changes(runtimes + "/" + nightly + "/opt/darling/libexec/darling", runtimes, nightly + ".manifest", sha256, &rehashed, cancel);
    if (difference.isEmpty() && !programs.isUndefined()) difference = programChanges(runtimes + "/" + nightly, programs.toObject(), cancel);
    LauncherLog::write("runtime", QString("checked the files of %1 in %2 ms, %3 hashed again").arg(nightly).arg(clock.elapsed()).arg(rehashed)
                                      + (difference.isEmpty() ? QString() : ": " + difference));
    if (difference.isEmpty()) return {};
    return refused + " are not those that were installed: " + difference + ". Undo the change, or " + wayOut;
}

QString preflight(const QString &launcher, const QProcessEnvironment &env, int timeoutMs, const std::atomic<bool> *cancel) {
    if (id(launcher).isEmpty()) return {};
    if (const QString broken = error(launcher); !broken.isEmpty()) return broken; // before anything runs
    if (const QString changed = changedFiles(launcher, cancel); !changed.isEmpty()) return changed;
    QProcess process;
    process.setProcessEnvironment(env);
    process.start(launcher, {"status", "--json"});
    const QString failed = QStringLiteral("Darling preflight (status --json) failed: ");
    if (!process.waitForStarted()) return failed + process.errorString();
    if (!process.waitForFinished(timeoutMs)) { process.kill(); process.waitForFinished(2000); return failed + "no answer in time."; }
    const QByteArray out = process.readAllStandardOutput();
    const QJsonObject status = QJsonDocument::fromJson(out).object();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 || status.isEmpty())
        return failed + "exit " + QString::number(process.exitCode()) + ": "
               + QString::fromLocal8Bit(out + process.readAllStandardError()).trimmed().left(1000);
    const auto part = [&](const char *name) { return status.value(name).toObject(); };
    QStringList problems;
    const QString mode = part("mode").value("selected").toString();
    if (mode != "rootless") problems << "it would run in mode '" + mode + "' instead of rootless";
    if (!part("host").value("userns_allowed").toBool())
        problems << "this host does not allow unprivileged user namespaces (sysctl or AppArmor)";
    const auto prefix = part("prefix");
    if (!prefix.value("error").toString().isEmpty()) problems << prefix.value("error").toString();
    const QString state = prefix.value("state").toString();
    if (state == "uninitialized") problems << "the prefix is not empty and not an initialized Darling prefix; nothing in it was changed. Choose an empty folder";
    if (state == "inspection-error") problems << "the prefix cannot be inspected";
    if (!part("image").value("exists").toBool()) problems << "the system image is missing";
    const auto container = part("container");
    if (container.value("running").toBool() && container.value("mode").toString() != "rootless")
        problems << "a container started in another mode is running in this prefix; stop it first";
    if (problems.isEmpty()) return {};
    for (const auto &warning : status.value("warnings").toArray()) problems << warning.toString();
    return "Darling cannot use this prefix:\n- " + problems.join("\n- ");
}

// The check before this may have taken long enough for another process to set the prefix up with another runtime.
static bool recordStart(const QString &launcher, const QString &prefix, QString *error) {
    const PrefixUpdate update = prefixUpdate(launcher, prefix);
    if (!update.needed()) return recordRuntime(launcher, prefix, error);
    if (error) *error = update.message(prefix);
    return false;
}

bool beforeStart(const QString &launcher, const QString &prefix, const QProcessEnvironment &env, PrefixGate::Start &gate, QString *error) {
    if (!gate.open(prefix, error)) return false; // first: nothing is run or recorded for a prefix being updated
    const QString problem = preflight(launcher, env);
    if (problem.isEmpty() && recordStart(launcher, prefix, error)) return true;
    gate.unlock();
    if (!problem.isEmpty() && error) *error = problem;
    return false;
}

void beforeStartAsync(const QString &launcher, const QString &prefix, const QProcessEnvironment &env, QObject *context,
                      std::function<void(std::unique_ptr<PrefixGate::Start>, const QString &)> done) {
    // Shared, so that the lock is let go when the continuation is dropped with its context.
    const auto gate = std::make_shared<std::unique_ptr<PrefixGate::Start>>(std::make_unique<PrefixGate::Start>());
    QString error;
    if (!(*gate)->open(prefix, &error)) return done(nullptr, error);
    const auto finish = [launcher, prefix, gate, done](QString problem) {
        if (problem.isEmpty() && recordStart(launcher, prefix, &problem)) return done(std::move(*gate), {});
        gate->reset();
        done(nullptr, problem);
    };
    if (id(launcher).isEmpty()) return finish({});
    auto *watcher = new QFutureWatcher<QString>(context);
    QObject::connect(watcher, &QFutureWatcherBase::finished, context, [watcher, finish] {
        watcher->deleteLater();
        finish(watcher->result());
    });
    // The watcher goes with its context, at the latest when the application quits: nobody waits for the answer then.
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    QObject::connect(watcher, &QObject::destroyed, [cancel] { cancel->store(true); });
    watcher->setFuture(QtConcurrent::run([launcher, env, cancel] { return preflight(launcher, env, 10000, cancel.get()); }));
}
}
