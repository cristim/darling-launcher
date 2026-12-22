// SPDX-License-Identifier: GPL-3.0-or-later
#include "frameworkresources.h"
#include "core.h"
#include "macho.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QStorageInfo>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FrameworkResources {
qint64 onDiskBytes(qint64 size) { return (size + 4095) / 4096 * 4096 + (size == 0 ? 4096 : 0); }
QByteArray readHead(int fd) {
    char buf[8]; ssize_t n; // 8 bytes: "FasdUAS" and "!<arch>\n" are the longest magics
    do n = ::pread(fd, buf, sizeof(buf), 0); while (n < 0 && errno == EINTR);
    return n > 0 ? QByteArray(buf, int(n)) : QByteArray();
}
namespace {
// Compiled GPU code ("MTLB"), compiled AppleScript ("FasdUAS") and static archives ("!<arch>\n") are code as well; all need more than 4 bytes of head.
bool isScriptOrCompiledCode(const QByteArray &head) {
    return head.startsWith("#!") || head.startsWith("MTLB") || head.startsWith("FasdUAS") || head.startsWith("!<arch>\n");
}
}
bool isExecutableCode(const QByteArray &head) { return MachO::hasMachOMagic(head) || isScriptOrCompiledCode(head); }
namespace {
using LauncherCore::fail;
using LauncherCore::within;

constexpr int kMaxDepth = 32;
constexpr int kMaxFrameworkNesting = 4;
constexpr qint64 kBlock = 4096; // a file, directory or symlink takes at least one block on the usual filesystems
const char *const kRoots[] = {"System/Library/Frameworks", "System/Library/PrivateFrameworks"};
const QStringList kCodeDirs{"XPCServices", "PlugIns", "Helpers", "MacOS"};
const QStringList kCodeDirSuffixes{".app", ".xpc", ".appex", ".kext", ".framework"};
const QStringList kCodeFileSuffixes{".dylib", ".so", ".a", ".o", ".metallib", ".scpt"};

bool hasSuffix(const QString &name, const QStringList &suffixes) {
    return std::any_of(suffixes.begin(), suffixes.end(), [&](const QString &s) { return name.endsWith(s, Qt::CaseInsensitive); });
}
bool isCodeDir(const QString &name) {
    return std::any_of(kCodeDirs.begin(), kCodeDirs.end(), [&](const QString &d) { return d.compare(name, Qt::CaseInsensitive) == 0; }) || hasSuffix(name, kCodeDirSuffixes);
}

QByteArray headOfPath(const QString &path) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    SafeFs::Fd guard(fd);
    return readHead(fd);
}
}
QByteArray linkText(const QString &path) {
    char buf[4096];
    const ssize_t n = ::readlink(QFile::encodeName(path).constData(), buf, sizeof(buf));
    return n > 0 && n < ssize_t(sizeof(buf)) ? QByteArray(buf, int(n)) : QByteArray();
}
// Byte-for-byte comparison of the open source file with a destination file of the same size. The destination is opened
// the way every other prefix access is (no symlinks, regular files only, never blocking on a planted FIFO).
bool sameContent(int sourceFd, const QString &prefix, const QString &rel) {
    qint64 size = 0; QString err;
    SafeFs::Fd other(SafeFs::openRead(prefix, rel, &size, &err));
    if (other.fd < 0) return false;
    constexpr qint64 kChunk = 1 << 20;
    QByteArray a(kChunk, Qt::Uninitialized), b(kChunk, Qt::Uninitialized);
    for (qint64 off = 0;;) {
        ssize_t n;
        do n = ::pread(sourceFd, a.data(), size_t(kChunk), off); while (n < 0 && errno == EINTR);
        if (n < 0) return false;
        ssize_t m;
        do m = ::pread(other.fd, b.data(), size_t(n), off); while (m < 0 && errno == EINTR);
        if (m != n || std::memcmp(a.constData(), b.constData(), size_t(n)) != 0) return false;
        if (n == 0) return true;
        off += n;
    }
}

namespace {
class Walker {
public:
    Walker(const QString &volume, const QString &prefix, Plan *plan, const Cancelled &cancelled, QString *error, const QStringList &only)
        : volume(volume), prefix(prefix), plan(plan), cancelled(cancelled), error(error), only(only) {}

    bool run() {
        bool any = false;
        unmatched = only;
        for (const char *rootName : kRoots) {
            const QString root = rootName;
            const QFileInfo source(volume + '/' + root);
            if (source.isSymLink() || !source.isDir()) continue; // a macOS without this directory is not an error by itself
            any = true;
            if (!checkDestinationParents(root)) return false;
            for (const QFileInfo &child : entries(root)) {
                if (cancelled && cancelled()) return fail(error, "Cancelled");
                const QString name = child.fileName();
                if (!name.endsWith(".framework")) continue;
                const QString base = name.chopped(int(strlen(".framework")));
                if (!only.isEmpty() && !only.contains(base)) continue;
                const QString rel = root + '/' + name;
                if (child.isSymLink()) { if (!symlink(rel, root)) return false; continue; }
                if (!child.isDir()) continue;
                unmatched.removeAll(base); // only a real directory counts: a link or file under that name is reported as unknown
                if (!framework(rel, 0)) return false;
            }
            if (unreadable) return false;
        }
        if (!any) return fail(error, "This macOS source has no System/Library/Frameworks or System/Library/PrivateFrameworks directory. Nothing to import.");
        if (!unmatched.isEmpty()) return fail(error, "No framework bundle with this name on the volume: " + unmatched.join(", "));
        return true;
    }

private:
    const QString volume, prefix;
    Plan *plan;
    const Cancelled &cancelled;
    QString *error;
    const QStringList only;
    mutable bool unreadable = false;
    QStringList unmatched; // names from `only` not seen yet

    // A directory that cannot be read fails the whole plan: listing it as empty would create it empty and report success.
    QList<QFileInfo> entries(const QString &rel) const {
        const QDir dir(volume + '/' + rel);
        if (!dir.isReadable()) { if (!unreadable) { unreadable = true; fail(error, "Cannot read " + rel + " on the volume"); } return {}; }
        return dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
    }
    bool checkDestinationParents(const QString &root) const {
        QString current = prefix;
        for (const QString &part : root.split('/')) {
            current += '/' + part;
            if (QFileInfo(current).isSymLink()) return fail(error, "Destination parent is a symlink: " + part + " (the import never follows symlinks in the prefix)");
        }
        return true;
    }

    // Each add* decides against the prefix: absent means create, identical means present, anything else is a conflict.
    // Returns whether to descend: not into a directory the prefix has as a symlink or a file.
    bool addDir(const QString &rel) {
        const QFileInfo dest(prefix + '/' + rel);
        if (dest.isSymLink() || (dest.exists() && !dest.isDir())) { plan->conflicts << rel; return false; }
        if (!dest.exists()) { plan->entries.append({Kind::Directory, rel, 0, {}}); ++plan->directories; plan->bytes += kBlock; }
        return true;
    }
    bool file(const QString &rel) {
        if (hasSuffix(rel, kCodeFileSuffixes)) { ++plan->skippedByName; return true; }
        qint64 size = 0; QString err;
        SafeFs::Fd fd(SafeFs::openRead(volume, rel, &size, &err));
        if (fd.fd < 0) return fail(error, err);
        const QByteArray head = readHead(fd.fd);
        if (MachO::hasMachOMagic(head)) { ++plan->skippedMachO; return true; }
        if (isScriptOrCompiledCode(head)) { ++plan->skippedScripts; return true; }
        const QFileInfo dest(prefix + '/' + rel);
        if (dest.isSymLink() || (dest.exists() && !dest.isFile())) plan->conflicts << rel;
        else if (!dest.exists()) { plan->entries.append({Kind::File, rel, size, {}}); ++plan->files; plan->apparentBytes += quint64(size); plan->bytes += quint64(onDiskBytes(size)); }
        else if (dest.size() == size && sameContent(fd.fd, prefix, rel)) { ++plan->alreadyPresent; plan->identical << rel; }
        else plan->conflicts << rel;
        return true;
    }
    // `root` is the bundle the link must stay inside.
    bool symlink(const QString &rel, const QString &root) {
        const QByteArray text = linkText(volume + '/' + rel);
        if (text.isEmpty() || text.startsWith('/')) { plan->refused << rel + ": absolute or unreadable symlink"; return true; }
        const QString resolved = QDir::cleanPath(rel.left(rel.lastIndexOf('/')) + '/' + QString::fromUtf8(text));
        const QString canonical = QFileInfo(volume + '/' + resolved).canonicalFilePath();
        const QString canonicalRoot = QFileInfo(volume + '/' + root).canonicalFilePath();
        if (!within(resolved, root)) { plan->refused << rel + ": symlink leaves the framework"; return true; }
        if (canonical.isEmpty()) { plan->refused << rel + ": dangling symlink"; return true; }
        if (!within(canonical, canonicalRoot)) { plan->refused << rel + ": symlink leaves the framework through another link"; return true; }
        if (QFileInfo(canonical).isFile()) { // a link to code is code
            const QByteArray head = headOfPath(canonical);
            if (MachO::hasMachOMagic(head)) { ++plan->skippedMachO; return true; }
            if (isScriptOrCompiledCode(head)) { ++plan->skippedScripts; return true; }
        }
        const QFileInfo dest(prefix + '/' + rel);
        if (!dest.isSymLink() && !dest.exists()) {
            plan->entries.append({Kind::Symlink, rel, 0, QString::fromUtf8(text)}); ++plan->symlinks; plan->bytes += kBlock;
        } else if (dest.isSymLink() && linkText(dest.filePath()) == text) { ++plan->alreadyPresent; plan->identical << rel; }
        else plan->conflicts << rel;
        return true;
    }
    bool resources(const QString &rel, const QString &root, int depth) {
        if (depth > kMaxDepth) return fail(error, "Directory nesting is too deep: " + rel);
        for (const QFileInfo &child : entries(rel)) {
            if (cancelled && cancelled()) return fail(error, "Cancelled");
            const QString name = child.fileName(), childRel = rel + '/' + name;
            if (child.isSymLink()) { if (!symlink(childRel, root)) return false; }
            else if (child.isDir()) {
                if (isCodeDir(name)) { ++plan->skippedByName; continue; }
                if (addDir(childRel) && !resources(childRel, root, depth + 1)) return false;
            }
            else if (child.isFile()) { if (!file(childRel)) return false; }
            else plan->refused << childRel + ": not a regular file";
        }
        return true;
    }
    bool framework(const QString &rel, int nesting) {
        ++plan->frameworks;
        if (!addDir(rel)) return true;
        const QString fwName = rel.mid(rel.lastIndexOf('/') + 1).chopped(int(strlen(".framework")));
        for (const QFileInfo &child : entries(rel)) {
            if (cancelled && cancelled()) return fail(error, "Cancelled");
            const QString name = child.fileName(), childRel = rel + '/' + name;
            if (name == "Versions" && child.isDir() && !child.isSymLink()) {
                if (addDir(childRel) && !versions(childRel, rel, fwName, nesting)) return false;
            } else if (!topLevelItem(child, childRel, rel, fwName, nesting)) return false;
        }
        return true;
    }
    bool versions(const QString &rel, const QString &root, const QString &fwName, int nesting) {
        for (const QFileInfo &child : entries(rel)) {
            const QString childRel = rel + '/' + child.fileName();
            if (child.isSymLink()) { if (!symlink(childRel, root)) return false; continue; }
            if (!child.isDir()) continue;
            if (!addDir(childRel)) continue;
            for (const QFileInfo &item : entries(childRel))
                if (!topLevelItem(item, childRel + '/' + item.fileName(), root, fwName, nesting)) return false;
        }
        return true;
    }
    // One entry of a framework directory or of Versions/<v>: only the resource parts are looked at.
    bool topLevelItem(const QFileInfo &item, const QString &rel, const QString &root, const QString &fwName, int nesting) {
        const QString name = item.fileName();
        const bool plain = !item.isSymLink();
        if (name == "Info.plist" || name == "version.plist") return plain ? (item.isFile() ? file(rel) : true) : symlink(rel, root);
        if (name == "Resources") {
            if (!plain) return symlink(rel, root);
            return !item.isDir() || !addDir(rel) || resources(rel, root, 0);
        }
        if (name == "Frameworks" && plain && item.isDir()) {
            if (!addDir(rel)) return true;
            for (const QFileInfo &nested : entries(rel)) {
                if (!nested.fileName().endsWith(".framework") || nested.isSymLink() || !nested.isDir()) continue;
                if (nesting + 1 > kMaxFrameworkNesting) { plan->refused << rel + '/' + nested.fileName() + ": frameworks nested too deeply"; continue; }
                if (!framework(rel + '/' + nested.fileName(), nesting + 1)) return false;
            }
            return true;
        }
        if (plain && item.isDir() && isCodeDir(name)) { ++plan->skippedByName; return true; }
        if (plain && item.isFile() && name == fwName) { // the framework binary, when the volume has one: counted, never copied
            const QByteArray head = headOfPath(item.filePath());
            if (MachO::hasMachOMagic(head)) ++plan->skippedMachO;
        }
        return true;
    }
};

}

bool buildPlan(const QString &volume, const QString &prefix, Plan *plan, QString *error, const Cancelled &cancelled, const QStringList &only) {
    *plan = Plan();
    if (!LauncherCore::validateLocations(volume, prefix, error)) return false;
    if (!Walker(volume, prefix, plan, cancelled, error, only).run()) return false;
    plan->availableBytes = QStorageInfo(prefix).bytesAvailable();
    return true;
}

namespace {
bool copyData(int in, int out, qint64 size, bool *cloned, QString *error) {
    if (size > 0 && ::ioctl(out, FICLONE, in) == 0) { *cloned = true; return true; }
    qint64 done = 0; bool kernelCopy = true;
    QByteArray buffer;
    while (done < size) {
        ssize_t n;
        if (kernelCopy) {
            n = ::copy_file_range(in, nullptr, out, nullptr, size_t(std::min<qint64>(size - done, 1 << 30)), 0);
            if (n < 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP || errno == EPERM)) { kernelCopy = false; continue; }
        } else {
            if (buffer.isEmpty()) buffer.resize(1 << 20);
            n = ::read(in, buffer.data(), size_t(std::min<qint64>(size - done, buffer.size())));
            for (ssize_t w = 0; n > 0 && w < n;) {
                const ssize_t m = ::write(out, buffer.constData() + w, size_t(n - w));
                if (m < 0 && errno == EINTR) continue;
                if (m <= 0) { n = -1; break; }
                w += m;
            }
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(error, QString("Cannot copy: ") + strerror(errno));
        if (n == 0) return fail(error, "The source file is shorter than when it was scanned");
        done += n;
    }
    return true;
}

// Returns false on error; *appeared is set when the destination showed up after the plan was made.
bool copyFile(const QString &volume, const QString &prefix, const Entry &entry, Result *result, bool *appeared, QString *error) {
    *appeared = false;
    const QFileInfo dest(prefix + '/' + entry.rel);
    if (dest.isSymLink() || dest.exists()) { *appeared = true; return true; }
    const int slash = entry.rel.lastIndexOf('/');
    const QString dir = entry.rel.left(slash), leaf = entry.rel.mid(slash + 1);
    // fixed length (a long leaf plus a suffix would pass NAME_MAX) and derived from the leaf, so a cut-short copy is found again
    const QString part = ".dlpart-" + QString::fromLatin1(QCryptographicHash::hash(leaf.toUtf8(), QCryptographicHash::Sha1).toHex().left(16));
    if (!SafeFs::removeFile(prefix, dir + '/' + part, error)) return false; // a copy that was cut short
    qint64 size = 0;
    SafeFs::Fd in(SafeFs::openRead(volume, entry.source.isEmpty() ? entry.rel : entry.source, &size, error));
    if (in.fd < 0) return false;
    // the source may have changed since the plan was made: code is checked again at the moment of copying
    const QByteArray head = readHead(in.fd);
    if (isExecutableCode(head)) return fail(error, entry.rel + " is executable code now; it changed since the plan was made. Nothing more was copied.");
    SafeFs::Fd out(SafeFs::openWrite(prefix, dir + '/' + part, 0644, 0755, false, nullptr, error));
    if (out.fd < 0) return false;
    bool cloned = false;
    struct stat st;
    bool ok = copyData(in.fd, out.fd, size, &cloned, error);
    if (ok && ::fstat(in.fd, &st) != 0) ok = fail(error, "Cannot stat " + entry.rel);
    if (ok && entry.mode && ::fchmod(out.fd, entry.mode & 0777) != 0) ok = fail(error, "Cannot set the mode of " + entry.rel + ": " + strerror(errno));
    if (ok) {
        const timespec times[2] = {{0, UTIME_OMIT}, st.st_mtim};
        ::futimens(out.fd, times);
        // flushed before the rename, so a crash cannot leave an empty file under the final name
        if (::fdatasync(out.fd) != 0 && errno != EINVAL) ok = fail(error, "Cannot flush " + entry.rel + ": " + strerror(errno));
    }
    // the bytes that were written, not the ones that were planned: a writable source may have changed while it was copied
    const QByteArray written = readHead(out.fd);
    if (ok && (MachO::hasMachOMagic(written) || isScriptOrCompiledCode(written))) ok = fail(error, entry.rel + " is executable code; it changed while it was copied. Nothing more was copied.");
    if (!ok) { QString ignored; SafeFs::removeFile(prefix, dir + '/' + part, &ignored); return false; }
    QString renameError;
    if (!SafeFs::renameInDir(prefix, dir, part, leaf, &renameError, true)) {
        QString ignored; SafeFs::removeFile(prefix, dir + '/' + part, &ignored);
        if (QFileInfo(prefix + '/' + entry.rel).isSymLink() || QFileInfo::exists(prefix + '/' + entry.rel)) { *appeared = true; return true; }
        return fail(error, renameError);
    }
    ++result->files; result->bytes += quint64(size); if (cloned) ++result->reflinked;
    return true;
}
}

void excludeRuntime(Plan *plan, const QString &runtimeTree) {
    QList<Entry> kept;
    for (const Entry &entry : std::as_const(plan->entries)) {
        if (!LauncherCore::runtimeShips(runtimeTree, entry.rel, entry.kind == Kind::Directory)) { kept << entry; continue; }
        plan->runtimeProvided << entry.rel;
        if (entry.kind == Kind::File) {
            --plan->files;
            plan->apparentBytes -= quint64(entry.size);
            plan->bytes -= quint64(onDiskBytes(entry.size));
        } else {
            --(entry.kind == Kind::Directory ? plan->directories : plan->symlinks);
            plan->bytes -= kBlock;
        }
    }
    plan->entries = kept;
    plan->shadowing.clear();
    for (const QString &rel : plan->identical + plan->conflicts)
        if (LauncherCore::runtimeShips(runtimeTree, rel)) plan->shadowing << rel;
}

QString shadowReport(const Plan &plan) {
    if (plan.shadowing.isEmpty()) return {};
    QString text = QString("Also in the Darling runtime, left unchanged: %1. Did an earlier import put these here? Then they hide the runtime's own. In a prefix made by copying the runtime they are Darling's own: keep them.\n").arg(plan.shadowing.size());
    for (const QString &rel : plan.shadowing.mid(0, 10)) text += "  /" + rel + '\n';
    if (plan.shadowing.size() > 10) text += QString("  ... and %1 more\n").arg(plan.shadowing.size() - 10);
    return text;
}

bool applyPlan(const QString &volume, const QString &prefix, const QString &runtimeTree, const Plan &scanned, Result *result, QString *error,
               const Progress &progress, const Cancelled &cancelled) {
    *result = Result();
    if (error) error->clear();
    if (!LauncherCore::validateLocations(volume, prefix, error)) return false;
    const QString tree = LauncherCore::runtimeTree(runtimeTree);
    if (tree.isEmpty()) return fail(error, "Cannot tell which Darling runtime this prefix runs on; nothing was copied.");
    Plan plan = scanned;
    excludeRuntime(&plan, tree);
    const qint64 available = QStorageInfo(prefix).bytesAvailable();
    if (available < 0) return fail(error, "Cannot determine the free space of the prefix; nothing was copied.");
    if (qint64(plan.bytes) + Plan::kReserveBytes > available)
        return fail(error, "Not enough free space: the import needs about " + formatBytes(plan.bytes) + " on disk plus a 512 MiB reserve, and the prefix has " + formatBytes(quint64(available)) + " free. Nothing was copied.");
    SafeFs::Fd lock(PrefixState::lockStopped(prefix, "the prefix", error));
    if (lock.fd < 0) return false;
    int done = 0;
    for (const Entry &entry : plan.entries) {
        if (cancelled && cancelled()) return fail(error, "Cancelled after " + QString::number(done) + " of " + QString::number(plan.entries.size()) + " items; run the import again to resume.");
        if (!PrefixState::stillStopped(prefix, error)) return false;
        bool appeared = false;
        switch (entry.kind) {
        case Kind::Directory:
            if (!SafeFs::ensureDirectory(prefix, entry.rel, 0755, error)) return false;
            ++result->directories; break;
        case Kind::Symlink: {
            const QFileInfo dest(prefix + '/' + entry.rel);
            if (dest.isSymLink() && linkText(dest.filePath()) == entry.target.toUtf8()) break;
            if (dest.isSymLink() || dest.exists()) { appeared = true; break; }
            if (!SafeFs::symlinkAt(prefix, entry.rel, entry.target, 0755, error)) return false;
            ++result->symlinks; break;
        }
        case Kind::File:
            if (!copyFile(volume, prefix, entry, result, &appeared, error)) return false;
            break;
        }
        if (appeared) ++result->appeared;
        if (progress) progress(++done, int(plan.entries.size()));
    }
    return true;
}

QString formatBytes(quint64 bytes) { return QLocale::c().formattedDataSize(qint64(bytes), 1, QLocale::DataSizeSIFormat); }

QString summarizeCopy(const Plan &plan) {
    QString text;
    text += QString("To copy: %1 files (%2 of data, about %3 on disk), %4 directories, %5 symlinks\n").arg(plan.files).arg(formatBytes(plan.apparentBytes)).arg(formatBytes(plan.bytes)).arg(plan.directories).arg(plan.symlinks);
    text += QString("Already present and identical: %1\n").arg(plan.alreadyPresent);
    return text;
}

QString requiredConflictMessages(const Plan &plan) {
    QString text;
    for (const QString &path : plan.requiredConflicts) text += "Conflict: " + path + " exists and differs; not replaced\n";
    return text;
}

QString summarizeIssues(const Plan &plan) {
    QString text;
    if (!plan.runtimeProvided.isEmpty()) text += QString("Provided by the Darling runtime, not copied: %1\n").arg(plan.runtimeProvided.size());
    text += shadowReport(plan);
    text += QString("Conflicts, left unchanged: %1\n").arg(plan.conflicts.size());
    for (const QString &item : plan.conflicts.mid(0, 10)) text += "  " + item + '\n';
    if (plan.conflicts.size() > 10) text += QString("  ... and %1 more\n").arg(plan.conflicts.size() - 10);
    text += QString("Refused source items: %1\n").arg(plan.refused.size());
    for (const QString &item : plan.refused.mid(0, 10)) text += "  " + item + '\n';
    if (plan.refused.size() > 10) text += QString("  ... and %1 more\n").arg(plan.refused.size() - 10);
    if (plan.availableBytes >= 0) text += QString("Free space on the prefix: %1%2\n").arg(formatBytes(quint64(plan.availableBytes)), plan.enoughSpace() ? "" : " (not enough)");
    return text;
}

QString summarize(const Plan &plan) {
    return QString("Framework bundles scanned: %1\n").arg(plan.frameworks) + summarizeCopy(plan)
        + QString("Skipped as executable code, never copied: %1 Mach-O files, %2 scripts or compiled script/GPU files, %3 items by name (XPCServices, PlugIns, Helpers, .app, .dylib, .metallib, .scpt and similar)\n")
              .arg(plan.skippedMachO).arg(plan.skippedScripts).arg(plan.skippedByName)
        + summarizeIssues(plan);
}
}
