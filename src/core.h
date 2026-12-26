// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <functional>

struct AppEntry {
    QString name;
    QString relativeBundle;
    QString executable;
    QString sourceRelative;
    QString blocked; // why it is never started; empty: it may be
    bool fromStore = false; // the catalog's "origin": "app-store"
};
// Exit status 173 is the convention by which a Mac app says that it found no App Store receipt. `darling exec` passes a
// status on unchanged, and no signal of the guest adds up to it (128 + signal). ipatool delivers no receipt.
inline constexpr int kNoReceiptStatus = 173;
inline QString noReceiptText(const QString &name) {
    return name + " probably quit because it found no App Store receipt. Apple adds one when an app is installed on a Mac; "
                  "ipatool does not deliver it, and the launcher does not work around the check.";
}
// Added to what an agent is told about a failure of an app from the App Store.
inline constexpr char kStoreAppRule[] = "This app comes from the App Store: never add, forge or fake a receipt, and never bypass, patch out "
                                        "or stub a receipt or licence check. If the failure comes from such a check, report that and stop. ";
struct AppPreview {
    QString relativeBundle;
    QString name;
    QString iconPath;
    quint64 bytes = 0;
};

struct MissingSymbol {
    QString symbol;
    QString referencedFrom;
    QString expectedIn;
    bool missingLibrary = false;
    bool valid() const { return (missingLibrary || !symbol.isEmpty()) && expectedIn.startsWith('/'); }
};

namespace LauncherCore {
QStringList discoverApps(const QString &volume);
enum class AppDiscoveryStatus { Success, InvalidInput, Unavailable };
AppDiscoveryStatus listAppsChecked(const QString &volume, QStringList *result, QString *error);
AppPreview appPreview(const QString &volume, const QString &relativeBundle);
QStringList mountedMacVolumes();
bool looksLikeMacVolume(const QString &root);
bool validateLocations(const QString &volume, const QString &prefix, QString *error);
// <bundle>/Contents/MacOS/<CFBundleExecutable> when it is a file, else empty.
QString bundleExecutable(const QString &bundle);
// CFBundleExecutable of the Info.plist at `plist` when it is one plain file name, else empty.
QString declaredExecutable(const QString &plist);
// The install step of importApp, for a bundle in any folder: refused when the runtime ships Applications/<name>, the
// prefix is not stopped or something is there already. destRelative receives Applications/<name>. `cancelled` is asked
// before each file. `record` runs under the prefix lock once the copy is complete and before it gets its name; when it
// fails, nothing is installed.
bool installBundle(const QString &folder, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, QString *destRelative, QString *error,
                   const std::function<bool()> &cancelled = {}, const std::function<bool(QString *)> &record = {});
// What installBundle of a bundle named appFolder would refuse, as far as it can be told before there is one.
bool checkInstall(const QString &prefix, const QString &runtimeTree, const QString &appFolder, QString *error);
bool importApp(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, AppEntry *result, QString *error);
bool importLibrary(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &expectedIn, QString *error);
// Copies <volume>/usr/share/langid into the prefix. `copied` lists relative files written (empty when already present and identical).
bool importLangidData(const QString &volume, const QString &prefix, const QString &runtimeTree, QStringList *copied, QString *error);
// trashedPath is empty when there was no app at the bundle and trashApp only dropped its record.
struct TrashReceipt { QString prefix, bundle, trashedPath; QJsonObject record; };
bool trashApp(const QString &prefix, const QString &bundle, QString *error, TrashReceipt *receipt = nullptr);
bool restoreApp(const TrashReceipt &receipt, QString *error);
MissingSymbol diagnose(const QString &output);

// The tree Darling puts below every prefix. `root` is an install root (holding libexec/darling) or that tree itself;
// an empty one is taken from the launcher's own location. Empty result: not a Darling runtime, so do not import.
QString runtimeTree(const QString &root, const QString &launcher = {});
// The runtime of a headless import: the explicit root, else DARLING_INSTALL_PREFIX, else the launcher settings.
QString configuredRuntimeTree(const QString &explicitRoot = {});
// True when the runtime has something at `rel`, or something other than a directory on the way there. With
// `directory`, a real directory at `rel` does not count: directories merge.
bool runtimeShips(const QString &tree, const QString &rel, bool directory = false);
struct PrefixCheck { QString name; bool ok; QString detail; };
QList<PrefixCheck> checkPrefix(const QString &launcher, const QString &runtimeRoot, const QString &prefix);
QList<PrefixCheck> repairPrefix(const QString &launcher, const QString &runtimeRoot, const QString &prefix);
// Why a catalog record's app must never be started; empty when the record has no "blocked". One that does not name a
// reason still blocks.
QString blockedReason(const QJsonObject &record);
// Why the catalog of prefix forbids starting the app of bundle now: a record of it is blocked, or the catalog cannot be
// read. Empty: it may be started.
QString startRefusal(const QString &prefix, const QString &bundle);
// Shared path/IO helpers (also used by the library import code).
bool fail(QString *error, const QString &message);
// <value> as one word of a shell command.
QString shellQuote(QString value);
bool confinedRelative(const QString &path);
bool within(const QString &child, const QString &root);
bool writeJsonAtomic(const QString &path, const QJsonObject &object, QString *error);
QString catalogPath(const QString &prefix);
QJsonObject loadCatalog(const QString &prefix);
bool saveCatalog(const QString &prefix, const QJsonObject &catalog, QString *error);
// loadCatalog for a caller that writes: a missing catalog is empty, one that cannot be read is an error.
bool readCatalog(const QString &prefix, QJsonObject *catalog, QString *error);
// Adds records to the catalog, in place of older ones of the same bundles.
bool recordApps(const QString &prefix, const QJsonArray &added, QString *error);
// Copies the Brewfile into the prefix; sha256 receives the hash of the staged bytes, which are what brew runs.
bool stageBrewfile(const QString &prefix, const QString &source, QString *guestPath, QString *sha256, QString *error);
QString issueDraft(const AppEntry &app, const QJsonArray &chain, const QString &output,
                   const QString &volume, const QString &prefix, const QString &darling, const QString &runtime = {});
}
