// SPDX-License-Identifier: GPL-3.0-or-later
#include "core.h"
#include "appneeds.h"
#include "sources.h"
#include "prefixstate.h"
#include "safefs.h"
#include "libraryimport.h"
#include <QSettings>
#include <sys/stat.h>
#include <cerrno>
#include "launchenv.h"
#include "nightlyruntime.h"
#include "prefixgate.h"
#include <QProcess>
#include <functional>
#include <QUuid>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStorageInfo>
#include <plist/plist.h>
#include <dirent.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>

namespace LauncherCore {
bool fail(QString *error, const QString &message) { if (error) *error = message; return false; }

bool confinedRelative(const QString &path) {
    if (path.isEmpty() || QDir::isAbsolutePath(path)) return false;
    for (const auto &part : path.split('/'))
        if (part.isEmpty() || part == "." || part == "..") return false;
    return true;
}

bool within(const QString &child, const QString &root) {
    return child == root || child.startsWith(root + '/');
}

bool writeJsonAtomic(const QString &path, const QJsonObject &object, QString *error) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return fail(error, "Cannot create directory for " + path);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return fail(error, file.errorString());
    file.write(QJsonDocument(object).toJson());
    if (!file.commit()) return fail(error, file.errorString());
    return true;
}
QString shellQuote(QString value) { value.replace("'", "'\\''"); return "'" + value + "'"; }
}

namespace {
using LauncherCore::fail;
using LauncherCore::confinedRelative;
using LauncherCore::within;
using LauncherCore::shellQuote;

// Appended to a refusal: an earlier import may have left a copy that hides the runtime's own.
QString shadowNote(const QString &tree, const QString &prefix, const QString &rel) {
    const QFileInfo copy(prefix + '/' + rel);
    if (!(copy.exists() || copy.isSymLink()) || !LauncherCore::runtimeShips(tree, rel)) return {};
    return " The prefix also holds " + copy.filePath() + ", left unchanged. If an earlier import put it there, it hides the runtime's own; in a prefix made by copying the runtime it is Darling's own, so keep it.";
}

bool copyTree(const QString &source, const QString &destination, const QString &sourceRoot, const QString &prefix, QString *error, const std::function<bool()> &cancelled) {
    QFileInfo info(source);
    if (cancelled && cancelled()) return fail(error, "The import was cancelled.");
    if (!info.isDir() && !PrefixState::stillStopped(prefix, error)) return false;
    if (info.isSymLink()) {
        const QString target = info.symLinkTarget();
        if (!within(QFileInfo(target).canonicalFilePath(), sourceRoot))
            return fail(error, "Symlink leaves the selected bundle: " + source);
        QString raw = QDir(QFileInfo(source).absolutePath()).relativeFilePath(target);
        if (!QFile::link(raw, destination)) return fail(error, "Cannot copy symlink: " + destination);
        return true;
    }
    if (info.isDir()) {
        if (!QDir().mkpath(destination)) return fail(error, "Cannot create: " + destination);
        QDir dir(source);
        for (const QFileInfo &child : dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System))
            if (!copyTree(child.absoluteFilePath(), destination + '/' + child.fileName(), sourceRoot, prefix, error, cancelled)) return false;
        return true;
    }
    if (!info.isFile() || !QFile::copy(source, destination)) return fail(error, "Cannot copy: " + source);
    QFile::setPermissions(destination, info.permissions());
    return true;
}

bool safeCopy(const QString &source, const QString &destination, const QString &volume, const QString &prefix, QString *error,
              const std::function<bool()> &cancelled = {}, const std::function<bool(QString *)> &record = {}) {
    const QString sourceRoot = QFileInfo(source).canonicalFilePath();
    const QString mounted = QFileInfo(volume).canonicalFilePath();
    if (sourceRoot.isEmpty() || !within(sourceRoot, mounted) || sourceRoot == mounted)
        return fail(error, "Source is outside the selected volume");
    const QString root = QFileInfo(prefix).canonicalFilePath();
    const QString relativeParent = QDir(prefix).relativeFilePath(QFileInfo(destination).absolutePath());
    if (relativeParent.startsWith("..") || QDir::isAbsolutePath(relativeParent))
        return fail(error, "Destination leaves the selected prefix");
    QString parent = prefix;
    for (const QString &part : relativeParent.split('/', Qt::SkipEmptyParts)) {
        if (part == ".") continue;
        parent += '/' + part;
        if (QFileInfo(parent).isSymLink() || !QDir().mkpath(parent) || !within(QFileInfo(parent).canonicalFilePath(), root))
            return fail(error, "Destination parent is unsafe: " + parent);
    }
    if (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink())
        return fail(error, "Destination already exists: " + destination);
    // Copied under a name nothing looks at, then renamed: the destination is never partial and never replaced.
    const QString part = ".dlpart-" + QUuid::createUuid().toString(QUuid::Id128), partPath = parent + '/' + part;
    // `record` comes before the rename: at no moment is the destination there without what it wrote.
    if (copyTree(source, partPath, sourceRoot, prefix, error, cancelled) && PrefixState::stillStopped(prefix, error)
        && (!record || record(error))
        && SafeFs::renameInDir(prefix, relativeParent, part, QFileInfo(destination).fileName(), error, true))
        return true;
    const QFileInfo left(partPath);
    if (!left.exists() && !left.isSymLink()) return false;
    QString kept; // the message below says that it is still there
    if (!PrefixState::prefixRunning(prefix) // only what this run made, and never under a guest
        && SafeFs::removeBelow(prefix, relativeParent + '/' + part, &kept))
        return false;
    if (error) *error += " An incomplete copy is left at " + partPath + "; it can be deleted once Darling is stopped.";
    return false;
}

// Relative path -> kind and content digest, so two trees compare equal without following symlinks.
// Only regular files are opened; a FIFO, socket or device node would block or misbehave, so it is rejected.
bool treeDigest(const QString &root, QMap<QString, QByteArray> *digest, QString *error) {
    QDirIterator files(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        files.next(); const QFileInfo info = files.fileInfo(); const QString relative = QDir(root).relativeFilePath(info.filePath());
        if (info.isSymLink()) { digest->insert(relative, "l:" + QDir(info.absolutePath()).relativeFilePath(info.symLinkTarget()).toUtf8()); continue; }
        if (info.isDir()) { digest->insert(relative, "d"); continue; }
        if (!info.isFile()) return fail(error, "Not a regular file (FIFO, socket or device): " + info.filePath());
        QFile file(info.filePath()); QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) return fail(error, "Cannot read: " + info.filePath());
        digest->insert(relative, "f:" + hash.result());
    }
    return true;
}

QString plistString(const QString &path, const char *key) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QByteArray bytes = file.readAll();
    plist_t root = nullptr;
    if (plist_from_memory(bytes.constData(), uint32_t(bytes.size()), &root, nullptr) != PLIST_ERR_SUCCESS || !root) return {};
    char *value = nullptr;
    plist_t item = plist_dict_get_item(root, key);
    if (item && plist_get_node_type(item) == PLIST_STRING) plist_get_string_val(item, &value);
    QString result = value ? QString::fromUtf8(value) : QString();
    free(value);
    plist_free(root);
    return result;
}
}

namespace LauncherCore {
bool looksLikeMacVolume(const QString &root) {
    return QDir(root + "/System/Library").exists() &&
           (QDir(root + "/Applications").exists() || QDir(root + "/System/Applications").exists());
}
QStringList mountedMacVolumes() {
    QStringList result;
    for (const auto &candidate : LauncherSources::candidates(LauncherSources::mounts()))
        if (candidate.usable()) result << candidate.root;
    return result;
}
static AppDiscoveryStatus discoverAppsAt(int rootFd, int systemFd, QStringList *result, QString *error) {
    constexpr int maxDepth = 64;
    QStringList found;
    bool hasApplicationsDirectory = false;
    auto failSystem = [&](const QString &path) {
        return fail(error, "Cannot enumerate source directory " + path + ": " + QString::fromLocal8Bit(std::strerror(errno)));
    };
    std::function<bool(int, const QString &, int)> scan = [&](int ownedFd, const QString &relative, int depth) {
        if (depth > maxDepth) { ::close(ownedFd); return fail(error, "Source directory nesting exceeds limit: " + relative); }
        DIR *directory = ::fdopendir(ownedFd);
        if (!directory) { const int saved = errno; ::close(ownedFd); errno = saved; return failSystem(relative); }
        const int directoryFd = ::dirfd(directory);
        bool ok = true;
        while (ok) {
            errno = 0;
            dirent *entry = ::readdir(directory);
            if (!entry) { if (errno != 0) ok = failSystem(relative); break; }
            if (entry->d_name[0] == '.') continue;
            struct stat info{};
            if (::fstatat(directoryFd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0) { ok = failSystem(relative); break; }
            if (!S_ISDIR(info.st_mode)) continue;
            const QByteArray rawName(entry->d_name);
            const QString decodedName = QFile::decodeName(rawName);
            if (QFile::encodeName(decodedName) != rawName) {
                fail(error, "Source directory name cannot be represented safely: " + relative);
                ok = false;
                break;
            }
            const QString child = relative + '/' + decodedName;
            if (child.endsWith(".app")) {
                const int bundleFd = ::openat(directoryFd, entry->d_name, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (bundleFd < 0) { ok = failSystem(child); break; }
                found << child;
                ::close(bundleFd);
                continue;
            }
            const int childFd = ::openat(directoryFd, entry->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (childFd < 0) { ok = failSystem(child); break; }
            ok = scan(childFd, child, depth + 1);
        }
        ::closedir(directory);
        return ok;
    };
    for (const QString &base : {QStringLiteral("Applications"), QStringLiteral("System/Applications")}) {
        const int separator = base.lastIndexOf('/');
        const QString parent = separator < 0 ? QString() : base.left(separator);
        const QString leaf = separator < 0 ? base : base.mid(separator + 1);
        const int parentFd = parent.isEmpty() ? rootFd : systemFd; // the caller's already-validated System, never reopened by name
        const QByteArray name = QFile::encodeName(leaf);
        struct stat info{};
        if (::fstatat(parentFd, name.constData(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            failSystem(base);
            return AppDiscoveryStatus::Unavailable;
        }
        hasApplicationsDirectory = true;
        if (!S_ISDIR(info.st_mode)) {
            fail(error, "Supported Applications path is not a directory: " + base);
            return AppDiscoveryStatus::InvalidInput;
        }
        const int baseFd = ::openat(parentFd, name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (baseFd < 0) {
            failSystem(base);
            return AppDiscoveryStatus::Unavailable;
        }
        if (!scan(baseFd, base, 0)) return AppDiscoveryStatus::Unavailable;
    }
    if (!hasApplicationsDirectory) { fail(error, "The source has no supported Applications directory"); return AppDiscoveryStatus::InvalidInput; }
    found.sort(Qt::CaseInsensitive);
    *result = std::move(found);
    if (error) error->clear();
    return AppDiscoveryStatus::Success;
}
AppDiscoveryStatus listAppsChecked(const QString &volume, QStringList *result, QString *error) {
    if (!result) { fail(error, "App discovery requires a result destination"); return AppDiscoveryStatus::InvalidInput; }
    result->clear();
    auto openFailure = [&](const QString &path) {
        const int saved = errno;
        fail(error, "Cannot open source directory " + path + ": " + QString::fromLocal8Bit(std::strerror(saved)));
        return saved == ENOENT || saved == ENOTDIR || saved == ELOOP ? AppDiscoveryStatus::InvalidInput : AppDiscoveryStatus::Unavailable;
    };
    const int rootFd = ::open(QFile::encodeName(volume).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootFd < 0) return openFailure(volume);
    const auto closeRoot = qScopeGuard([&] { ::close(rootFd); });
    const int systemFd = ::openat(rootFd, "System", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (systemFd < 0) return openFailure("System");
    const auto closeSystem = qScopeGuard([&] { ::close(systemFd); });
    const int libraryFd = ::openat(systemFd, "Library", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (libraryFd < 0) return openFailure("System/Library");
    ::close(libraryFd);
    return discoverAppsAt(rootFd, systemFd, result, error);
}
QStringList discoverApps(const QString &volume) {
    QStringList found;
    const QString root = QFileInfo(volume).canonicalFilePath();
    if (root.isEmpty()) return found;
    std::function<void(const QString &)> scan = [&](const QString &relative) {
        QDir directory(volume + '/' + relative);
        const QString canonical = QFileInfo(directory.path()).canonicalFilePath();
        if (!canonical.startsWith(root + '/')) return;
        for (const auto &item : directory.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
            const QString path = relative + '/' + item.fileName();
            if (item.fileName().endsWith(".app")) found << path;
            else scan(path);
        }
    };
    for (const QString &base : {"Applications", "System/Applications"}) {
        scan(base);
    }
    found.sort(Qt::CaseInsensitive);
    return found;
}
AppPreview appPreview(const QString &volume, const QString &relativeBundle) {
    if (!confinedRelative(relativeBundle) || !relativeBundle.endsWith(".app")) return {};
    const QString source = volume + '/' + relativeBundle;
    const QString root = QFileInfo(source).canonicalFilePath();
    if (root.isEmpty() || !within(root, QFileInfo(volume).canonicalFilePath())) return {};
    AppPreview preview{relativeBundle, QFileInfo(source).completeBaseName(), {}, 0};
    const bool flat = !QFileInfo::exists(root + "/Contents") && QFileInfo(root + "/Info.plist").isFile(); // an iOS bundle
    const QString contents = flat ? root : root + "/Contents";
    const QString plist = contents + "/Info.plist";
    if (within(QFileInfo(plist).canonicalFilePath(), root)) {
        QString name = plistString(plist, "CFBundleDisplayName");
        if (name.isEmpty()) name = plistString(plist, "CFBundleName");
        if (!name.isEmpty()) preview.name = name;
        QString icon = plistString(plist, "CFBundleIconFile");
        if (icon.isEmpty()) icon = plistString(plist, "CFBundleIconName");
        if (confinedRelative(icon)) {
            QString candidate = contents + (flat ? "/" : "/Resources/") + icon;
            if (!QFileInfo::exists(candidate)) candidate += flat ? ".png" : ".icns";
            QString resolved = QFileInfo(candidate).canonicalFilePath();
            if (!resolved.isEmpty() && within(resolved, root)) preview.iconPath = resolved;
        }
    }
    QDirIterator files(root, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        files.next(); auto info = files.fileInfo();
        if (info.isFile() && !info.isSymLink()) preview.bytes += quint64(info.size());
    }
    return preview;
}

bool validateLocations(const QString &volume, const QString &prefix, QString *error) {
    QString v = QFileInfo(volume).canonicalFilePath();
    QString p = QFileInfo(prefix).canonicalFilePath();
    if (v.isEmpty() || !QFileInfo(v).isDir() || v == "/") return fail(error, "Select a mounted macOS volume directory");
    if (p.isEmpty() || !QFileInfo(p).isDir() || p == "/") return fail(error, "Select an existing prefix directory");
    if (within(p, v) || within(v, p)) return fail(error, "Volume and prefix must be separate");
    return true;
}

QString declaredExecutable(const QString &plist) {
    const QString name = QFileInfo(plist).isFile() ? plistString(plist, "CFBundleExecutable") : QString();
    return !name.contains('/') && confinedRelative(name) ? name : QString();
}

QString bundleExecutable(const QString &bundle) {
    const QString name = declaredExecutable(bundle + "/Contents/Info.plist"); // the bundle may be guest-writable
    const QString path = bundle + "/Contents/MacOS/" + name;
    return !name.isEmpty() && QFileInfo(path).isFile() ? path : QString();
}

static bool runtimeAllowsApp(const QString &prefix, const QString &runtimeTree, const QString &destination, QString *error) {
    const QString tree = LauncherCore::runtimeTree(runtimeTree);
    if (tree.isEmpty()) return fail(error, "Cannot tell which Darling runtime this prefix runs on (no System/Library below the runtime root or its libexec/darling); nothing was copied.");
    if (runtimeShips(tree, destination))
        return fail(error, "The Darling runtime already ships /" + destination + "; nothing was copied." + shadowNote(tree, prefix, destination));
    return true;
}

bool checkInstall(const QString &prefix, const QString &runtimeTree, const QString &appFolder, QString *error) {
    const QString destination = "Applications/" + appFolder;
    if (!runtimeAllowsApp(prefix, runtimeTree, destination, error)) return false;
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    const QFileInfo present(prefix + '/' + destination);
    if (present.exists() || present.isSymLink()) return fail(error, "Destination already exists: " + present.filePath());
    QJsonObject catalog;
    return readCatalog(prefix, &catalog, error);
}

bool installBundle(const QString &folder, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, QString *destRelative, QString *error,
                   const std::function<bool()> &cancelled, const std::function<bool(QString *)> &record) {
    const QString source = folder + '/' + relativeBundle;
    const QString destination = "Applications/" + QFileInfo(source).fileName();
    if (!runtimeAllowsApp(prefix, runtimeTree, destination, error)) return false;
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    if (!safeCopy(source, prefix + '/' + destination, folder, prefix, error, cancelled, record)) return false;
    if (destRelative) *destRelative = destination;
    return true;
}

bool importApp(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &relativeBundle, AppEntry *result, QString *error) {
    if (!validateLocations(volume, prefix, error)) return false;
    if (!confinedRelative(relativeBundle) || !relativeBundle.endsWith(".app") || !discoverApps(volume).contains(relativeBundle))
        return fail(error, "Select an app discovered on the volume");
    const QString source = volume + '/' + relativeBundle;
    const QString executable = declaredExecutable(source + "/Contents/Info.plist");
    if (executable.isEmpty()) return fail(error, "Bundle has no valid CFBundleExecutable");
    if (!QFileInfo::exists(source + "/Contents/MacOS/" + executable))
        return fail(error, "Bundle executable is missing");
    // Asked before the copy: an app that cannot be recorded afterwards would be there unlisted.
    QJsonObject catalog;
    if (!readCatalog(prefix, &catalog, error)) return false;
    QString destRelative;
    if (!installBundle(volume, prefix, runtimeTree, relativeBundle, &destRelative, error)) return false;
    QString displayName = plistString(source + "/Contents/Info.plist", "CFBundleDisplayName");
    if (displayName.isEmpty()) displayName = plistString(source + "/Contents/Info.plist", "CFBundleName");
    if (displayName.isEmpty()) displayName = QFileInfo(source).completeBaseName();
    if (result) *result = {displayName, destRelative, executable, relativeBundle};
    return true;
}

bool trashApp(const QString &prefix, const QString &bundle, QString *error, TrashReceipt *receipt) {
    const QString root = QFileInfo(prefix).canonicalFilePath();
    if (root.isEmpty() || root == "/" || !confinedRelative(bundle) || !bundle.startsWith("Applications/") || !bundle.endsWith(".app")) return fail(error, "Select a catalogued imported app in a private prefix");
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    QJsonObject catalog;
    if (!readCatalog(prefix, &catalog, error)) return false;
    auto records = catalog.value("apps").toArray();
    int selected = -1;
    for (int index = 0; index < records.size(); ++index) if (records[index].toObject().value("bundle").toString() == bundle) { selected = index; break; }
    if (selected < 0) return fail(error, "App is not in this prefix's import catalog");
    const QString source = prefix + '/' + bundle;
    struct stat present;
    // A record whose app never got there (or is gone): only the records go. A dangling link is something.
    if (::lstat(QFile::encodeName(source).constData(), &present) != 0 && errno == ENOENT) {
        QJsonArray others;
        for (const auto &record : records)
            if (record.toObject().value("bundle").toString() != bundle) others.append(record);
        catalog.insert("apps", others);
        if (!saveCatalog(prefix, catalog, error)) return false;
        if (receipt) *receipt = {root, bundle, {}, {}}; // nothing was moved, so there is nothing to restore
        return true;
    }
    QFileInfo info(source);
    if (!info.isDir() || info.isSymLink() || !within(info.canonicalFilePath(), root)) return fail(error, "Imported app path is unsafe");
    QString parent = prefix;
    for (const auto &part : bundle.split('/').mid(0, bundle.split('/').size() - 1)) {
        parent += '/' + part; if (QFileInfo(parent).isSymLink()) return fail(error, "Imported app parent is a symlink");
    }
    QString trash = prefix;
    for (const auto &part : QStringList{".darling-launcher", "trash", QUuid::createUuid().toString(QUuid::WithoutBraces)}) {
        trash += '/' + part;
        if (QFileInfo(trash).isSymLink() || !QDir().mkpath(trash) || !within(QFileInfo(trash).canonicalFilePath(), root)) return fail(error, "Prefix trash path is unsafe");
    }
    const QString destination = trash + '/' + info.fileName();
    if (!QDir().rename(source, destination)) return fail(error, "Cannot move imported app to prefix trash");
    const auto record = records[selected].toObject();
    records.removeAt(selected); catalog.insert("apps", records);
    if (!saveCatalog(prefix, catalog, error)) {
        if (!QDir().rename(destination, source)) return fail(error, "Catalog update failed; app remains recoverable at " + destination);
        return false;
    }
    if (receipt) *receipt = {root, bundle, destination, record};
    return true;
}

bool restoreApp(const TrashReceipt &receipt, QString *error) {
    const QString root = QFileInfo(receipt.prefix).canonicalFilePath();
    if (root.isEmpty() || root == "/" || root != receipt.prefix || !confinedRelative(receipt.bundle) || !receipt.bundle.startsWith("Applications/") || !receipt.bundle.endsWith(".app") || receipt.record.value("bundle").toString() != receipt.bundle)
        return fail(error, "Invalid trash receipt");
    SafeFs::Fd lock(PrefixState::lockStopped(root, "the prefix", error));
    if (lock.fd < 0) return false;
    const QString trashRoot = root + "/.darling-launcher/trash";
    const QFileInfo trashed(receipt.trashedPath);
    if (!trashed.isDir() || trashed.isSymLink() || !within(trashed.canonicalFilePath(), trashRoot)) return fail(error, "Trashed app is no longer safely available");
    QString path = root;
    for (const auto &part : QStringList{".darling-launcher", "trash"}) {
        path += '/' + part; if (QFileInfo(path).isSymLink()) return fail(error, "Trash parent is a symlink");
    }
    if (QFileInfo(trashed.absolutePath()).isSymLink()) return fail(error, "Trash entry parent is a symlink");
    QString destination = root + '/' + receipt.bundle;
    path = root;
    for (const auto &part : receipt.bundle.split('/').mid(0, receipt.bundle.split('/').size() - 1)) {
        path += '/' + part;
        if (QFileInfo(path).isSymLink() || !QFileInfo(path).isDir() || !within(QFileInfo(path).canonicalFilePath(), root)) return fail(error, "Restore destination parent is unsafe");
    }
    QJsonObject catalog;
    if (!readCatalog(root, &catalog, error)) return false;
    auto records = catalog.value("apps").toArray();
    for (const auto &record : records) if (record.toObject().value("bundle").toString() == receipt.bundle) return fail(error, "An app with this bundle is already catalogued");
    if (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink()) return fail(error, "Restore would overwrite an existing app");
    if (!QDir().rename(receipt.trashedPath, destination)) return fail(error, "Cannot restore app");
    records.append(receipt.record); catalog.insert("apps", records);
    if (!saveCatalog(root, catalog, error)) {
        if (!QDir().rename(destination, receipt.trashedPath)) return fail(error, "Catalog update failed; restored app remains at " + destination);
        return false;
    }
    return true;
}

bool importLibrary(const QString &volume, const QString &prefix, const QString &runtimeTree, const QString &expectedIn, QString *error) {
    if (!validateLocations(volume, prefix, error)) return false;
    if (!expectedIn.startsWith('/') || !confinedRelative(expectedIn.mid(1)))
        return fail(error, "Loader library path is not absolute and confined");
    QString relative = expectedIn.mid(1);
    const QRegularExpression framework(R"((^|/)([^/]+\.framework)(/|$))");
    auto match = framework.match(relative);
    if (match.hasMatch()) relative = relative.left(match.capturedEnd(2));
    if (!relative.startsWith("System/Library/") && !relative.startsWith("usr/lib/") && !relative.startsWith("Library/Frameworks/"))
        return fail(error, "Library path is outside supported macOS system locations");
    // pinned and runtime-provided libraries are Darling's; a framework the runtime has is refused as a whole
    if (!checkRuntimeAllows(runtimeTree, expectedIn, false, error)) {
        if (error) *error += shadowNote(LauncherCore::runtimeTree(runtimeTree), prefix, expectedIn.mid(1));
        return false;
    }
    if (!QFileInfo(volume + expectedIn).isFile())
        return fail(error, "The source has no standalone library file at " + expectedIn + ". Framework resources alone cannot satisfy the loader. The library may reside in the macOS dyld shared cache; cache extraction is not supported. No library was imported.");
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    return safeCopy(volume + '/' + relative, prefix + '/' + relative, volume, prefix, error);
}

bool importLangidData(const QString &volume, const QString &prefix, const QString &runtimeTree, QStringList *copied, QString *error) {
    if (copied) copied->clear();
    if (!validateLocations(volume, prefix, error)) return false;
    if (LauncherCore::runtimeTree(runtimeTree).isEmpty()) return fail(error, "Cannot tell which Darling runtime this prefix runs on (no System/Library below the runtime root or its libexec/darling); nothing was copied.");
    if (runtimeShips(LauncherCore::runtimeTree(runtimeTree), "usr/share/langid"))
        return fail(error, "The Darling runtime already provides /usr/share/langid; nothing was copied."
                               + shadowNote(LauncherCore::runtimeTree(runtimeTree), prefix, "usr/share/langid"));
    const QString source = volume + "/usr/share/langid", destination = prefix + "/usr/share/langid";
    if (!QFileInfo(source).isDir())
        return fail(error, "This macOS source has no /usr/share/langid directory. Nothing was copied; the language data may not exist on this macOS version.");
    const QString sourceRoot = QFileInfo(source).canonicalFilePath();
    if (!within(sourceRoot, QFileInfo(volume).canonicalFilePath())) return fail(error, "Source is outside the selected volume");
    QMap<QString, QByteArray> wanted;
    if (!treeDigest(sourceRoot, &wanted, error)) return false;
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    if (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink()) {
        if (QFileInfo(destination).isSymLink() || !within(QFileInfo(destination).canonicalFilePath(), QFileInfo(prefix).canonicalFilePath()))
            return fail(error, "Destination is unsafe: " + destination);
        QMap<QString, QByteArray> present;
        if (!treeDigest(destination, &present, error)) return false;
        if (present == wanted) return true;
        return fail(error, "The prefix already has a different /usr/share/langid; it was left unchanged. Move it aside to import again.");
    }
    if (!safeCopy(source, destination, volume, prefix, error)) return false;
    if (copied) for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) if (it.value() != "d") *copied << it.key();
    return true;
}

QString runtimeTree(const QString &root, const QString &launcher) {
    QString base = root;
    const QString binary = QFileInfo(launcher).canonicalFilePath(); // empty when missing: never the current directory
    if (base.isEmpty() && !binary.isEmpty()) {
        QDir install(QFileInfo(binary).path());
        install.cdUp();
        base = install.absolutePath();
    }
    if (!QDir::isAbsolutePath(base)) return {};
    for (const QString &tree : {base + "/libexec/darling", base})
        if (QFileInfo(tree + "/System/Library").isDir()) return tree;
    return {};
}
QString configuredRuntimeTree(const QString &explicitRoot) {
    if (!explicitRoot.isEmpty()) return runtimeTree(explicitRoot);
    const QString fromEnvironment = qEnvironmentVariable("DARLING_INSTALL_PREFIX");
    if (!fromEnvironment.isEmpty()) return runtimeTree(fromEnvironment);
    const QSettings settings("cristim", "darling-launcher");
    return runtimeTree(settings.value("runtimeRoot").toString(), settings.value("darling").toString());
}
bool runtimeShips(const QString &tree, const QString &rel, bool directory) {
    QString path = tree;
    const QStringList parts = rel.split('/');
    for (int i = 0; i < parts.size(); ++i) {
        path += '/' + parts[i];
        struct stat st;
        if (::lstat(QFile::encodeName(path).constData(), &st) != 0) return errno != ENOENT; // unknown counts as shipped
        if (!S_ISDIR(st.st_mode)) return true;
    }
    return !directory;
}

MissingSymbol diagnose(const QString &output) {
    QRegularExpression expression(R"(Symbol not found:\s*([^\s]+)\s+Referenced from:\s*([^\n]+)\n\s*Expected in:\s*(/[^\s]+))");
    auto match = expression.match(output);
    if (match.hasMatch()) return {match.captured(1), match.captured(2).trimmed(), match.captured(3)};
    static const QRegularExpression path(R"(^/\S+$)");
    for (const auto &f : AppNeeds::parseLog(output))
        if (f.kind == AppNeeds::Finding::Library && f.reason.startsWith("image not found") && path.match(f.name).hasMatch())
            return {{}, f.referencedFrom, f.name, true};
    return {};
}

QString blockedReason(const QJsonObject &record) {
    if (!record.contains("blocked")) return {};
    const QString reason = record.value("blocked").toString();
    return reason.isEmpty() ? QString("The prefix catalog marks it as blocked.") : reason;
}
QString startRefusal(const QString &prefix, const QString &bundle) {
    QJsonObject catalog;
    QString why;
    if (!readCatalog(prefix, &catalog, &why)) return why;
    for (const auto &item : catalog.value("apps").toArray()) {
        const QJsonObject record = item.toObject();
        if (record.value("bundle").toString() != bundle) continue;
        if (const QString reason = blockedReason(record); !reason.isEmpty()) return reason;
    }
    return {};
}
QString catalogPath(const QString &prefix) { return prefix + "/.darling-launcher/catalog.json"; }
QJsonObject loadCatalog(const QString &prefix) {
    QFile file(catalogPath(prefix));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}
bool saveCatalog(const QString &prefix, const QJsonObject &catalog, QString *error) {
    return writeJsonAtomic(catalogPath(prefix), catalog, error);
}
bool readCatalog(const QString &prefix, QJsonObject *catalog, QString *error) {
    *catalog = {};
    const QFileInfo info(catalogPath(prefix));
    if (!info.exists() && !info.isSymLink()) return true;
    QFile file(info.filePath());
    if (info.isFile() && file.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        const QJsonValue apps = document.object().value("apps");
        if (document.isObject() && (apps.isUndefined() || apps.isArray())) {
            *catalog = document.object();
            return true;
        }
    }
    return fail(error, "The prefix catalog cannot be read, so it was left as it is: " + info.filePath());
}
bool recordApps(const QString &prefix, const QJsonArray &added, QString *error) {
    QJsonObject catalog;
    if (!readCatalog(prefix, &catalog, error)) return false;
    QStringList bundles;
    for (const auto &record : added) bundles << record.toObject().value("bundle").toString();
    QJsonArray apps;
    for (const auto &record : catalog.value("apps").toArray())
        if (!bundles.contains(record.toObject().value("bundle").toString())) apps.append(record);
    for (const auto &record : added) apps.append(record);
    catalog.insert("apps", apps);
    return saveCatalog(prefix, catalog, error);
}
bool stageBrewfile(const QString &prefix, const QString &source, QString *guestPath, QString *sha256, QString *error) {
    if (!QFileInfo(prefix).isDir()) return fail(error, "Prefix does not exist");
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly)) return fail(error, input.errorString());
    QByteArray data = input.readAll();
    if (QRegularExpression(R"((?m)^\s*mas(?:\s|\())").match(QString::fromUtf8(data)).hasMatch())
        return fail(error, "MAS entries need a separate Apple ID workflow");
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    QString directory = prefix + "/.darling-launcher";
    if (QFileInfo(directory).isSymLink() || !QDir().mkpath(directory))
        return fail(error, "Cannot create a safe Brewfile staging directory");
    QSaveFile target(directory + "/Brewfile");
    if (!target.open(QIODevice::WriteOnly) || target.write(data) != data.size() || !target.commit())
        return fail(error, "Cannot stage Brewfile");
    if (guestPath) *guestPath = "/.darling-launcher/Brewfile";
    if (sha256) *sha256 = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    return true;
}
QString issueDraft(const AppEntry &app, const QJsonArray &chain, const QString &output,
                   const QString &volume, const QString &prefix, const QString &darling, const QString &runtime) {
    QString text = "# Proposed Darling issue: " + app.name + " launch dependency\n\n";
    text += "## Local provenance (review before sharing)\n- Source volume: `" + volume + "`\n- Source bundle: `" + volume + "/" + app.sourceRelative + "`\n- Prefix: `" + prefix + "`\n- Host launcher: `" + darling + "`\n\n";
    if (!runtime.isEmpty()) text += "- Runtime install root: `" + runtime + "`\n";
    QFile provenance(prefix + "/.darling-launcher/build-provenance.json");
    if (provenance.open(QIODevice::ReadOnly)) {
        auto bytes = provenance.readAll();
        text += "- Build provenance: `" + provenance.fileName() + "`\n- Provenance SHA-256: `" + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) + "`\n\n";
    }
    QString command = "DPREFIX=" + shellQuote(prefix) + ' ';
    if (!runtime.isEmpty()) command += "DARLING_INSTALL_PREFIX=" + shellQuote(runtime) + ' ';
    if (!NightlyRuntime::id(darling).isEmpty()) command += "DARLING_ROOTLESS=1 ";
    command += shellQuote(darling) + " exec " + shellQuote('/' + app.relativeBundle + "/Contents/MacOS/" + app.executable);
    text += "## Reproduction\n1. Select the volume and prefix above.\n2. Import the bundle above.\n3. Run `" + command + "`.\n\n";
    text += "## Dependency chain (loader interface output)\n";
    for (const auto &entry : chain) {
        auto item = entry.toObject();
        text += "- " + (item.value("symbol").toString().isEmpty() ? "Library not loaded: " : item.value("symbol").toString() + " expected in ") + item.value("library").toString() + "; action: " + item.value("action").toString() + "\n";
        if (!item.value("sourceLibrary").toString().isEmpty()) text += "  - Imported source: `" + item.value("sourceLibrary").toString() + "`\n";
        if (!item.value("loaderOutput").toString().isEmpty()) text += "\n```text\n" + item.value("loaderOutput").toString().left(8000) + "\n```\n";
    }
    text += "\n## Latest loader output\n```text\n" + output.left(8000) + "\n```\n\n";
    text += "Provenance: user-selected mounted macOS volume; app and library payloads remain private in the local prefix. No binary implementation was inspected.\n";
    return text;
}
}

namespace LauncherCore {
namespace {
struct GuestRun { bool ok; QString output; };
GuestRun runInPrefix(const QString &launcher, const QString &runtimeRoot, const QString &prefix, const QStringList &args, int timeoutMs = 120000) {
    QProcess process; QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    LaunchEnv::stripDyld(&env); // maintenance run: never the dyld cache variables
    QString error;
    const bool stop = args.value(0) == "shutdown";
    PrefixGate::Start gate;
    if (!LaunchEnv::useRuntime(stop ? LaunchEnv::Purpose::Stop : LaunchEnv::Purpose::Start, &env, launcher, runtimeRoot, prefix, &error)
        || (!stop && !NightlyRuntime::beforeStart(launcher, prefix, env, gate, &error))) return {false, error};
    process.setProcessEnvironment(env); process.setProcessChannelMode(QProcess::MergedChannels); process.start(launcher, args);
    if (!process.waitForStarted(timeoutMs)) return {false, process.errorString()};
    QElapsedTimer clock; clock.start();
    while (process.state() != QProcess::NotRunning && clock.elapsed() < timeoutMs) { process.waitForFinished(100); gate.releaseIfServerSeen(); }
    if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(2000); return {false, "timed out after " + QString::number(timeoutMs / 1000) + " seconds"}; }
    return {process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0, QString::fromLocal8Bit(process.readAll()).trimmed()};
}
}
QList<PrefixCheck> checkPrefix(const QString &launcher, const QString &runtimeRoot, const QString &prefix) {
    QList<PrefixCheck> checks;
    auto check = [&](const QString &name, const QStringList &args, const QString &expected = {}) {
        const auto run = runInPrefix(launcher, runtimeRoot, prefix, args);
        checks << PrefixCheck{name, run.ok && (expected.isEmpty() || run.output.contains(expected)), run.output.left(300)};
    };
    check("Prefix starts and runs a shell", {"shell", "/usr/bin/true"});
    check("Command-line tools run", {"exec", "/bin/echo", "launcher-check"}, "launcher-check");
    check("System reports Darwin", {"exec", "/usr/bin/uname", "-s"}, "Darwin");
    for (const QString &library : {"/usr/lib/libSystem.B.dylib", "/usr/lib/libc++.1.dylib", "/usr/lib/libobjc.A.dylib"})
        check("Library present: " + library, {"exec", "/bin/ls", library}, library);
    return checks;
}
QList<PrefixCheck> repairPrefix(const QString &launcher, const QString &runtimeRoot, const QString &prefix) {
    QList<PrefixCheck> steps;
    // Repair restarts the prefix, so it must not even stop one that it may not start again.
    if (const auto update = NightlyRuntime::prefixUpdate(launcher, prefix); update.needed()) return {{"Prefix needs update", false, update.message(prefix)}};
    QString refusal;
    if (!PrefixGate::Start().open(prefix, &refusal)) return {{"Prefix cannot be started", false, refusal}};
    if (const QString changed = NightlyRuntime::changedFiles(launcher); !changed.isEmpty()) return {{"Prefix cannot be started", false, changed}};
    const auto stop = runInPrefix(launcher, runtimeRoot, prefix, {"shutdown"}, 30000);
    steps << PrefixCheck{"Stop stale prefix processes", stop.ok, stop.output.left(300)};
    const auto init = runInPrefix(launcher, runtimeRoot, prefix, {"shell", "/usr/bin/true"});
    steps << PrefixCheck{"Re-initialize the prefix", init.ok, init.output.left(300)};
    return steps + checkPrefix(launcher, runtimeRoot, prefix);
}
}
