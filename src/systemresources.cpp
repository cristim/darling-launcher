// SPDX-License-Identifier: GPL-3.0-or-later
#include "systemresources.h"
#include "core.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SystemResources {
using FrameworkResources::Entry;
using FrameworkResources::Kind;
using FrameworkResources::Plan;
using LauncherCore::confinedRelative;
using LauncherCore::fail;
using LauncherCore::within;

namespace {
const QString sfSymbols = "System/Library/PrivateFrameworks/SFSymbols.framework";
QList<Link> sfSymbolsLinks() { return {{sfSymbols + "/Versions/Current", "A"}, {sfSymbols + "/Resources", "Versions/Current/Resources"}}; }
}

const QList<Resource> &resources() {
    // SwiftUICore reads the asset catalog from this bundle; Darling has no CoreServices folder of its own.
    static const QList<Resource> table{
        {"SystemAppearance", "System/Library/CoreServices/SystemAppearance.bundle", "System/Library/CoreServices/SystemAppearance.bundle", true},
        // /System/Library/CoreServices/CoreGlyphs*.bundle are links into the SFSymbols framework on macOS; the data is read
        // through the framework's Resources directory, so the bundles and the framework's skeleton links come as a pair.
        {"CoreGlyphs", sfSymbols + "/Versions/A/Resources/CoreGlyphs.bundle", sfSymbols + "/Versions/A/Resources/CoreGlyphs.bundle", true, sfSymbolsLinks()},
        {"CoreGlyphsPrivate", sfSymbols + "/Versions/A/Resources/CoreGlyphsPrivate.bundle", sfSymbols + "/Versions/A/Resources/CoreGlyphsPrivate.bundle", true, sfSymbolsLinks()},
    };
    return table;
}

namespace {
constexpr int kMaxDepth = 32;
constexpr qint64 kBlock = 4096;

QByteArray linkText(const QString &path) {
    char buf[4096];
    const ssize_t n = ::readlink(QFile::encodeName(path).constData(), buf, sizeof(buf));
    return n > 0 && n < ssize_t(sizeof(buf)) ? QByteArray(buf, int(n)) : QByteArray();
}

// A trimmed duplicate of the framework Walker (frameworkresources.cpp), kept apart: that one is private, filters by
// framework layout and name, and exporting it would put the framework import's behavior at risk for one table.
// One resource: source path `src` (below the volume) is mirrored at `dst` (below the prefix).
class Walker {
public:
    Walker(const QString &volume, const QString &prefix, Plan *plan, const FrameworkResources::Cancelled &cancelled, QString *error)
        : volume(volume), prefix(prefix), plan(plan), cancelled(cancelled), error(error) {}

    bool resource(const Resource &r) {
        auto seenDst = walkedDestinations.constFind(r.destination);
        if (seenDst != walkedDestinations.constEnd()) {
            if (seenDst.value() != r.source)
                return fail(error, r.name + ": destination collides with another resource at " + r.destination);
            for (const Link &link : r.links) if (!planLink(r.name, link)) return false;
            return true;
        }
        walkedDestinations.insert(r.destination, r.source);
        srcRoot = r.source; required = r.required;
        QString where;
        for (const QString &part : r.source.split('/')) { // no symlink in the source path: nothing is followed out of the tree
            where += (where.isEmpty() ? "" : "/") + part;
            if (QFileInfo(volume + '/' + where).isSymLink()) return fail(error, r.name + ": the source path contains a symlink: " + where);
        }
        if (!destinationOk(r.name, r.destination, true)) return false;
        const QFileInfo info(volume + '/' + r.source);
        if (!info.exists()) {
            const QString message = r.name + ": not found on this macOS source: " + r.source;
            if (r.required) return fail(error, "Required macOS resource missing: " + message + ". Nothing was imported.");
            plan->refused << message + " (optional, skipped)";
            return true;
        }
        const int before = plan->refused.size();
        if (info.isDir()) { if (addDir(r.destination) && !tree(r.source, r.destination, 0)) return false; }
        else if (info.isFile()) { if (!file(r.source, r.destination)) return false; }
        else plan->refused << r.source + ": not a regular file or directory";
        if (r.required && plan->refused.size() > before) return fail(error, "Required macOS resource " + r.name + " has items that cannot be imported, nothing was imported: " + plan->refused[before]);
        for (const Link &link : r.links) if (!planLink(r.name, link)) return false;
        return true;
    }
    bool checkLinkCollisions() const {
        for (auto it = linksSeen.constBegin(); it != linksSeen.constEnd(); ++it) {
            const QString &l = it.key();
            if (resourceDirs.contains(l) || resourceFilesOrLinks.contains(l))
                return fail(error, "Planned symlink collides with a resource destination: " + l);
            for (const QString &d : resourceDirs)
                if (d.startsWith(l + '/'))
                    return fail(error, "Planned symlink " + l + " collides with parent of resource directory " + d);
            for (auto f = resourceFilesOrLinks.constBegin(); f != resourceFilesOrLinks.constEnd(); ++f) {
                if (f.key().startsWith(l + '/'))
                    return fail(error, "Planned symlink " + l + " collides with parent of resource item " + f.key());
                if (l.startsWith(f.key() + '/'))
                    return fail(error, "Planned symlink " + l + " cannot sit beneath non-directory resource item " + f.key());
            }
            for (auto it2 = linksSeen.constBegin(); it2 != linksSeen.constEnd(); ++it2)
                if (it2.key().startsWith(l + '/'))
                    return fail(error, "Planned symlink " + l + " collides with parent of symlink " + it2.key());
        }
        return true;
    }

private:
    const QString volume, prefix;
    QHash<QString, QString> linksSeen;
    QHash<QString, QString> walkedDestinations;
    QSet<QString> resourceDirs;
    QHash<QString, QString> resourceFilesOrLinks;
    // No symlink and no regular file among the prefix components of `path` (the last one too when `leaf`).
    bool destinationOk(const QString &name, const QString &path, bool leaf) {
        QString where;
        for (const QString &part : path.split('/')) {
            where += (where.isEmpty() ? "" : "/") + part;
            const bool last = where == path;
            if (last && !leaf) break;
            const QFileInfo component(prefix + '/' + where);
            if (component.isSymLink()) return fail(error, name + ": a destination path component is a symlink in the prefix: " + where + " (the import never follows symlinks in the prefix)");
            if (!last && component.exists() && !component.isDir()) return fail(error, name + ": a destination parent in the prefix is not a directory: " + where);
        }
        return true;
    }
    bool planLink(const QString &name, const Link &link) {
        auto seen = linksSeen.constFind(link.path);
        if (seen != linksSeen.constEnd()) {
            if (seen.value() != link.target)
                return fail(error, name + ": conflicting symlink targets for " + link.path + ": " + seen.value() + " vs " + link.target);
            return true;
        }
        linksSeen.insert(link.path, link.target);
        if (!destinationOk(name, link.path, false)) return false;
        const QFileInfo dest(prefix + '/' + link.path);
        const QByteArray text = link.target.toUtf8();
        if (!dest.isSymLink() && !dest.exists()) {
            plan->entries.append({Kind::Symlink, link.path, 0, link.target, 0, {}}); ++plan->symlinks; plan->bytes += kBlock;
        } else if (dest.isSymLink() && linkText(dest.filePath()) == text) ++plan->alreadyPresent;
        else conflict(link.path);
        return true;
    }
    Plan *plan;
    const FrameworkResources::Cancelled &cancelled;
    QString *error;
    QString srcRoot;
    bool required = false;
    void conflict(const QString &dst) { plan->conflicts << dst; if (required) plan->requiredConflicts << dst; }

    // Returns whether to descend: not into a directory the prefix has as a symlink or a file.
    bool addDir(const QString &dst) {
        if (resourceFilesOrLinks.contains(dst)) return fail(error, "Planned directory collides with a resource item at " + dst);
        if (resourceDirs.contains(dst)) return true;
        resourceDirs.insert(dst);
        const QFileInfo dest(prefix + '/' + dst);
        if (dest.isSymLink() || (dest.exists() && !dest.isDir())) { conflict(dst); return false; }
        if (!dest.exists()) { plan->entries.append({Kind::Directory, dst, 0, {}, 0, {}}); ++plan->directories; plan->bytes += kBlock; }
        return true;
    }
    bool file(const QString &src, const QString &dst) {
        qint64 size = 0; QString err;
        SafeFs::Fd fd(SafeFs::openRead(volume, src, &size, &err));
        if (fd.fd < 0) return fail(error, err);
        if (FrameworkResources::isExecutableCode(FrameworkResources::readHead(fd.fd))) { plan->refused << src + ": executable code, not copied"; return true; }
        if (resourceDirs.contains(dst)) return fail(error, "Planned file collides with a resource directory at " + dst);
        auto prev = resourceFilesOrLinks.constFind(dst);
        if (prev != resourceFilesOrLinks.constEnd()) {
            if (prev.value() == src) return true;
            return fail(error, "Planned file collides with another resource item at " + dst);
        }
        resourceFilesOrLinks.insert(dst, src);
        struct stat st;
        if (::fstat(fd.fd, &st) != 0) return fail(error, "Cannot stat " + src);
        const QFileInfo dest(prefix + '/' + dst);
        if (dest.isSymLink() || (dest.exists() && !dest.isFile())) conflict(dst);
        else if (!dest.exists()) {
            plan->entries.append({Kind::File, dst, size, {}, quint32(st.st_mode & 0755), src == dst ? QString() : src});
            ++plan->files; plan->apparentBytes += quint64(size); plan->bytes += quint64(FrameworkResources::onDiskBytes(size));
        } else if (dest.size() == size && FrameworkResources::sameContent(fd.fd, dest.filePath())) ++plan->alreadyPresent;
        else conflict(dst);
        return true;
    }
    bool symlink(const QString &src, const QString &dst) {
        const QByteArray text = linkText(volume + '/' + src);
        if (text.isEmpty() || text.startsWith('/')) { plan->refused << src + ": absolute or unreadable symlink"; return true; }
        const QString resolved = QDir::cleanPath(src.left(src.lastIndexOf('/')) + '/' + QString::fromUtf8(text));
        const QString canonical = QFileInfo(volume + '/' + resolved).canonicalFilePath();
        const QString canonicalRoot = QFileInfo(volume + '/' + srcRoot).canonicalFilePath();
        if (!within(resolved, srcRoot)) { plan->refused << src + ": symlink leaves the resource"; return true; }
        if (canonical.isEmpty()) { plan->refused << src + ": dangling symlink"; return true; }
        if (!within(canonical, canonicalRoot)) { plan->refused << src + ": symlink leaves the resource through another link"; return true; }
        if (resourceDirs.contains(dst)) return fail(error, "Planned symlink collides with a resource directory at " + dst);
        auto prev = resourceFilesOrLinks.constFind(dst);
        if (prev != resourceFilesOrLinks.constEnd()) {
            if (prev.value() == src) return true;
            return fail(error, "Planned symlink collides with another resource item at " + dst);
        }
        resourceFilesOrLinks.insert(dst, src);
        const QFileInfo dest(prefix + '/' + dst);
        if (!dest.isSymLink() && !dest.exists()) {
            plan->entries.append({Kind::Symlink, dst, 0, QString::fromUtf8(text), 0, {}}); ++plan->symlinks; plan->bytes += kBlock;
        } else if (dest.isSymLink() && linkText(dest.filePath()) == text) ++plan->alreadyPresent;
        else conflict(dst);
        return true;
    }
    bool tree(const QString &src, const QString &dst, int depth) {
        if (depth > kMaxDepth) return fail(error, "Directory nesting is too deep: " + src);
        if (!QDir(volume + '/' + src).isReadable()) return fail(error, "Cannot read the source directory: " + src + ". Nothing was imported.");
        const auto children = QDir(volume + '/' + src).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
        for (const QFileInfo &child : children) {
            if (cancelled && cancelled()) return fail(error, "Cancelled");
            const QString childSrc = src + '/' + child.fileName(), childDst = dst + '/' + child.fileName();
            if (child.isSymLink()) { if (!symlink(childSrc, childDst)) return false; }
            else if (child.isDir()) { if (addDir(childDst) && !tree(childSrc, childDst, depth + 1)) return false; }
            else if (child.isFile()) { if (!file(childSrc, childDst)) return false; }
            else plan->refused << childSrc + ": not a regular file";
        }
        return true;
    }
};
}

bool validateLink(const QString &name, const Link &link, QString *error) {
    if (!confinedRelative(link.path) || !link.path.contains('/'))
        return fail(error, name + ": the link path is not a plain path inside the prefix: " + link.path);
    const QString parent = link.path.left(link.path.lastIndexOf('/'));
    if (link.target.isEmpty() || QDir::isAbsolutePath(link.target) || !within(QDir::cleanPath(parent + '/' + link.target), parent))
        return fail(error, name + ": the link " + link.path + " -> " + link.target + " must have a relative target that stays inside " + parent);
    return true;
}

bool sameResource(const Resource &a, const Resource &b) {
    return a.name == b.name || a.source == b.source || a.destination == b.destination;
}

int findResource(const QList<Resource> &table, const Resource &resource) {
    for (int i = 0; i < table.size(); ++i)
        if (sameResource(table[i], resource)) return i;
    return -1;
}

static bool matchesResource(const Resource &r, const QString &item) {
    return r.name == item || (r.source == r.destination && item == '/' + r.source);
}

static bool matchesOnly(const Resource &r, const QStringList &only) {
    for (const QString &item : only)
        if (matchesResource(r, item)) return true;
    return false;
}

bool buildPlan(const QString &volume, const QString &prefix, Plan *plan, QString *error, const QStringList &only,
               const QList<Resource> &table, const FrameworkResources::Cancelled &cancelled) {
    *plan = Plan();
    if (!LauncherCore::validateLocations(volume, prefix, error)) return false;
    QStringList normalizedOnly;
    for (QString item : only) {
        if (item.startsWith('/') && item.size() > 1 && item.endsWith('/')) item.chop(1);
        if (!normalizedOnly.contains(item)) normalizedOnly << item;
    }
    QStringList unmatched = normalizedOnly, valid;
    for (const Resource &r : table) {
        valid << r.name;
        if (!confinedRelative(r.source)) return fail(error, r.name + ": the source path is not a plain path below the macOS root: " + r.source);
        if (!confinedRelative(r.destination)) return fail(error, r.name + ": the destination is not a plain path inside the prefix: " + r.destination);
        for (int i = unmatched.size() - 1; i >= 0; --i)
            if (matchesResource(r, unmatched[i])) unmatched.removeAt(i);
        for (const Link &l : r.links)
            if (!validateLink(r.name, l, error)) return false;
    }
    if (!unmatched.isEmpty()) return fail(error, "No system resource with this name in the table: " + unmatched.join(", ") + ". Valid names: " + valid.join(", "));
    Walker walker(volume, prefix, plan, cancelled, error);
    for (const Resource &r : table)
        if ((normalizedOnly.isEmpty() || matchesOnly(r, normalizedOnly)) && !walker.resource(r)) return false;
    if (!walker.checkLinkCollisions()) return false;
    plan->availableBytes = QStorageInfo(prefix).bytesAvailable();
    return true;
}

QString summarize(const Plan &plan) { return FrameworkResources::summarizeCopy(plan) + FrameworkResources::summarizeIssues(plan); }

bool parseGuestPath(const QString &absolute, QString *relative, QString *error) {
    static const QStringList roots{"System", "Library", "usr", "private"};
    const QString allowed = "Allowed roots: /System, /Library, /usr, /private.";
    if (!absolute.startsWith('/')) return fail(error, "Not an absolute macOS path: " + absolute + ". " + allowed);
    QString rel = absolute.mid(1);
    if (rel.endsWith('/')) rel.chop(1);
    if (!confinedRelative(rel)) return fail(error, "Not a plain path (no empty, . or .. parts): " + absolute);
    if (!roots.contains(rel.section('/', 0, 0))) return fail(error, "Outside the allowed roots: " + absolute + ". " + allowed);
    if (rel.count('/') < 2) return fail(error, "Too broad, give a path at least three components deep (for example /System/Library/CoreServices/X.bundle): " + absolute);
    if (relative) *relative = rel;
    return true;
}

bool adHocResource(const QString &absolute, Resource *resource, QString *error) {
    QString rel;
    if (!parseGuestPath(absolute, &rel, error)) return false;
    *resource = {'/' + rel, rel, rel, true};
    return true;
}

bool parseListFile(const QByteArray &text, QList<Resource> *resources, QString *error) {
    resources->clear();
    int number = 0;
    for (const QByteArray &raw : text.split('\n')) {
        ++number;
        const QString line = QString::fromUtf8(raw).trimmed();
        if (line.isEmpty() || line.startsWith('#')) continue;
        Resource r; QString why;
        if (!adHocResource(line, &r, &why)) return fail(error, "line " + QString::number(number) + ": " + why);
        resources->append(r);
    }
    return true;
}

QString listFilePath() { return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/darling-launcher/system-resources.txt"; }

bool loadListFile(const QString &file, QList<Resource> *resources, QString *error) {
    resources->clear();
    QFile f(file);
    if (!f.exists()) return true;
    if (!f.open(QIODevice::ReadOnly)) return fail(error, "Cannot read " + file + ": " + f.errorString());
    QString why;
    if (!parseListFile(f.readAll(), resources, &why)) return fail(error, file + ": " + why);
    return true;
}

bool appendToListFile(const QString &file, const QString &absolute, QString *error) {
    Resource r;
    if (!adHocResource(absolute, &r, error)) return false;
    QList<Resource> existing;
    if (!loadListFile(file, &existing, error)) return false;
    for (const Resource &e : existing) if (e.name == r.name) return true;
    QByteArray old;
    { QFile f(file); if (f.open(QIODevice::ReadOnly)) old = f.readAll(); }
    if (!old.isEmpty() && !old.endsWith('\n')) old += '\n';
    if (!QDir().mkpath(QFileInfo(file).absolutePath())) return fail(error, "Cannot create the folder of " + file);
    QSaveFile out(file);
    if (!out.open(QIODevice::WriteOnly) || out.write(old + r.name.toUtf8() + "\n") < 0 || !out.commit()) return fail(error, "Cannot write " + file + ": " + out.errorString());
    return true;
}
}
