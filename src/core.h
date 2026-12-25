// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

struct AppEntry {
    QString name;
    QString relativeBundle;
    QString executable;
    QString sourceRelative;
};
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
// prefix is not stopped or something is there already. destRelative receives Applications/<name>.
bool installBundle(const QString &folder, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, QString *destRelative, QString *error);
bool importApp(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, AppEntry *result, QString *error);
bool importLibrary(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &expectedIn, QString *error);
// Copies <volume>/usr/share/langid into the prefix. `copied` lists relative files written (empty when already present and identical).
bool importLangidData(const QString &volume, const QString &prefix, const QString &runtimeTree, QStringList *copied, QString *error);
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
// Copies the Brewfile into the prefix; sha256 receives the hash of the staged bytes, which are what brew runs.
bool stageBrewfile(const QString &prefix, const QString &source, QString *guestPath, QString *sha256, QString *error);
QString issueDraft(const AppEntry &app, const QJsonArray &chain, const QString &output,
                   const QString &volume, const QString &prefix, const QString &darling, const QString &runtime = {});
}
