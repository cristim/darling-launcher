// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>

class QObject;
namespace PrefixGate { class Start; }

// An installed darlinghq nightly (<data>/runtimes/nightly-<date>-<sha10>/opt/darling) used as the Darling runtime.
// Its launcher is not setuid, so it runs rootless; its default prefix is <data>/prefixes/<id>.
namespace NightlyRuntime {
// The id when <launcher> is a nightly's bin/darling (existing or not), else empty.
QString id(const QString &launcher);
QString launcherPath(const QString &runtimeDir);
QString installRoot(const QString &runtimeDir);
// Why the nightly behind <launcher> cannot be used, or empty (also for a launcher that is no nightly).
QString error(const QString &launcher);
// The default prefix all nightlies share, apart from the prefixes of other runtimes.
QString sharedPrefix();

// The "prefix needs update" state: an initialized or recorded prefix whose last runtime is not <launcher>. Both are
// empty otherwise. Only a change from or to a nightly counts: other runtimes keep sharing prefixes as before.
// <from> is "unknown" when nothing is recorded for a nightly, or the record cannot be read.
struct PrefixUpdate {
    QString from, to;
    bool needed() const { return !to.isEmpty(); }
    QString message(const QString &prefix) const;
};
PrefixUpdate prefixUpdate(const QString &launcher, const QString &prefix);
// What is recorded for <prefix>; empty when there is no record or it cannot be read.
QJsonObject record(const QString &prefix);
// Which record file of <prefix> cannot be used and why, or empty.
QString recordProblem(const QString &prefix);
// For tests: runs after each record is read.
std::function<void()> &recordReadHook();
// Whether there is a record file for <prefix>, readable or not.
bool hasRecord(const QString &prefix);
// The manifest digest in the receipt of <nightly>; empty for one installed before there were manifests, or not installed.
bool manifestDigest(const QString &nightly, QByteArray *sha256, QString *error);
// Puts into *programs, by name, the sha256 of everything directly in the host programs' folder of the nightly in
// <runtimeDir>; empty for what is not a regular file.
bool hashPrograms(const QString &runtimeDir, QJsonObject *programs, QString *error, const std::atomic<bool> *cancel = nullptr);
// The launcher recorded as the last to start <prefix>, or empty.
QString recordedLauncher(const QString &prefix);
// Saves the runtime and prefix the launcher uses from now on. False when the settings cannot be written.
bool saveSelection(const QString &launcher, const QString &installRoot, const QString &prefix);
// Remembers, in the launcher's own data outside the prefix, the runtime that is about to start it; call it before the
// start, since never_setuid is true only for a folder that is still absent or empty. The store keeps a recorded nightly. Fails for a nightly while one is being removed, or that is gone.
bool recordRuntime(const QString &launcher, const QString &prefix, QString *error);

// The two fields a prefix update holds a nightly with, in the record of the prefix: `update_to` and `rollback_runtime`.
enum class Pin { UpdateTo, Rollback };
// Sets <pin> to the installed nightly <nightly>, or clears it when empty, in every record of <prefix>. Setting needs a
// record of the launcher's own data folder, and records that agree on the runtime. False while a nightly is being removed.
bool setPin(const QString &prefix, Pin pin, const QString &nightly, QString *error);

// Why the files of the nightly behind <launcher> are not those that were installed, with the way out, or empty (also
// for another runtime, and for what a nightly installed by an older launcher cannot be compared with, which the log says). Takes a moment,
// and much longer when every file has to be hashed again: keep it off a GUI thread.
QString changedFiles(const QString &launcher, const std::atomic<bool> *cancel = nullptr);
// Checks the files of a nightly against its install manifest and receipt, then runs `darling status --json` with <env>; returns
// what would stop the nightly, or empty. Empty for other runtimes.
QString preflight(const QString &launcher, const QProcessEnvironment &env, int timeoutMs = 10000, const std::atomic<bool> *cancel = nullptr);
// What every start of a prefix does first: take <gate>, preflight, then prefixUpdate once more and recordRuntime. The caller keeps <gate> until
// the server is seen or its process ends; a refused start holds nothing.
bool beforeStart(const QString &launcher, const QString &prefix, const QProcessEnvironment &env, PrefixGate::Start &gate, QString *error);
// beforeStart for a thread that must not block. For a nightly the preflight runs in a worker and <done> is called later
// on this thread, or never once <context> is gone, which also ends the file check; otherwise it is called before this returns. <done> gets the gate,
// held since before the check, or null and why nothing may be started.
void beforeStartAsync(const QString &launcher, const QString &prefix, const QProcessEnvironment &env, QObject *context,
                      std::function<void(std::unique_ptr<PrefixGate::Start> gate, const QString &error)> done);
}
