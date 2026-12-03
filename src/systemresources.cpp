// SPDX-License-Identifier: GPL-3.0-or-later
#include "systemresources.h"
#include "core.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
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

const QList<Resource> &resources() {
    // SwiftUICore reads the asset catalog from this bundle; Darling has no CoreServices folder of its own.
    static const QList<Resource> table{
        {"SystemAppearance", "System/Library/CoreServices/SystemAppearance.bundle", "System/Library/CoreServices/SystemAppearance.bundle", true},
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
        srcRoot = r.source; required = r.required;
        QString where;
        for (const QString &part : r.source.split('/')) { // no symlink in the source path: nothing is followed out of the tree
            where += (where.isEmpty() ? "" : "/") + part;
            if (QFileInfo(volume + '/' + where).isSymLink()) return fail(error, r.name + ": the source path contains a symlink: " + where);
        }
        where.clear();
        for (const QString &part : r.destination.split('/')) {
            where += (where.isEmpty() ? "" : "/") + part;
            if (QFileInfo(prefix + '/' + where).isSymLink()) return fail(error, r.name + ": a destination path component is a symlink in the prefix: " + where + " (the import never follows symlinks in the prefix)");
            const QFileInfo component(prefix + '/' + where);
            if (where != r.destination && component.exists() && !component.isDir()) return fail(error, r.name + ": a destination parent in the prefix is not a directory: " + where);
        }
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
        return true;
    }

private:
    const QString volume, prefix;
    Plan *plan;
    const FrameworkResources::Cancelled &cancelled;
    QString *error;
    QString srcRoot;
    bool required = false;
    void conflict(const QString &dst) { plan->conflicts << dst; if (required) plan->requiredConflicts << dst; }

    // Returns whether to descend: not into a directory the prefix has as a symlink or a file.
    bool addDir(const QString &dst) {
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

bool buildPlan(const QString &volume, const QString &prefix, Plan *plan, QString *error, const QStringList &only,
               const QList<Resource> &table, const FrameworkResources::Cancelled &cancelled) {
    *plan = Plan();
    if (!LauncherCore::validateLocations(volume, prefix, error)) return false;
    QStringList unmatched = only, valid;
    for (const Resource &r : table) {
        valid << r.name;
        if (!confinedRelative(r.source)) return fail(error, r.name + ": the source path is not a plain path below the macOS root: " + r.source);
        if (!confinedRelative(r.destination)) return fail(error, r.name + ": the destination is not a plain path inside the prefix: " + r.destination);
        unmatched.removeAll(r.name);
    }
    if (!unmatched.isEmpty()) return fail(error, "No system resource with this name in the table: " + unmatched.join(", ") + ". Valid names: " + valid.join(", "));
    Walker walker(volume, prefix, plan, cancelled, error);
    for (const Resource &r : table)
        if ((only.isEmpty() || only.contains(r.name)) && !walker.resource(r)) return false;
    plan->availableBytes = QStorageInfo(prefix).bytesAvailable();
    return true;
}

QString summarize(const Plan &plan) { return FrameworkResources::summarizeCopy(plan) + FrameworkResources::summarizeIssues(plan); }
}
