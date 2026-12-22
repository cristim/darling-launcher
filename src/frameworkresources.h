// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>

// Imports the on-disk resource parts of the macOS framework bundles whose code lives in the dyld shared cache:
// for every <volume>/System/Library/{Frameworks,PrivateFrameworks}/*.framework (and framework bundles nested in
// Versions/<v>/Frameworks) it copies Info.plist, version.plist and Resources/ to the same path in the prefix, keeping
// the Versions/Current layout and symlinks. Executable code is never copied: the framework binary, any file that starts
// with a Mach-O or fat magic (whatever its name), "#!" scripts, compiled GPU code ("MTLB") and compiled AppleScript
// ("FasdUAS") by magic, *.dylib/*.so/*.a/*.o/*.metallib/*.scpt by name, and the directories XPCServices,
// PlugIns, Helpers, MacOS and anything named *.app, *.xpc, *.appex, *.kext or *.framework inside Resources.
// Nothing in the prefix is ever replaced: an existing file that differs is reported as a conflict and left alone.
namespace FrameworkResources {
enum class Kind { Directory, File, Symlink };
struct Entry {
    Kind kind;
    QString rel;    // path below the prefix; also the path below the volume unless `source` says otherwise
    qint64 size = 0; // File only
    QString target;  // Symlink only: the raw link text, copied verbatim
    quint32 mode = 0; // File only: permission bits to give the copy; 0 keeps the default of 0644
    QString source;   // File only: path below the volume when it differs from `rel`
};
struct Plan {
    QList<Entry> entries; // only what is missing in the prefix, parents before children
    int frameworks = 0;   // framework bundles visited, nested ones included
    int files = 0, directories = 0, symlinks = 0; // entries to create
    quint64 bytes = 0;    // the size estimate: what the entries take on disk (4 KiB blocks per file, directory and symlink)
    quint64 apparentBytes = 0; // sum of the file lengths
    int alreadyPresent = 0; // files and symlinks identical to what the prefix has
    int skippedMachO = 0, skippedScripts = 0, skippedByName = 0;
    QStringList conflicts; // present in the prefix but different or of another kind: left unchanged
    QStringList requiredConflicts; // the conflicts under an entry that is required: a caller must not report success for these
    QStringList refused;   // source items not imported: absolute, escaping or dangling symlinks, special files
    QStringList runtimeProvided; // dropped by excludeRuntime: the runtime has them, a copy would shadow its own
    QStringList identical; // already in the prefix with the same content
    QStringList shadowing; // set by excludeRuntime: in the prefix although the runtime ships its own
    qint64 availableBytes = -1; // free space on the prefix filesystem

    // Free space left untouched after the copy, so a nearly full disk is not driven to zero.
    static constexpr qint64 kReserveBytes = 512ll * 1024 * 1024;
    // Unknown free space counts as not enough: a nearly full disk must not be assumed to have room.
    bool enoughSpace() const { return availableBytes >= 0 && qint64(bytes) + kReserveBytes <= availableBytes; }
};
using Cancelled = std::function<bool()>;

// Building blocks the system resource import (systemresources.h) shares with this one, so both copy and judge files alike.
// True for the head of a file that is executable code by magic: Mach-O or fat, "#!", compiled GPU code, compiled AppleScript.
bool isExecutableCode(const QByteArray &head);
// The first bytes of an open file, read at offset 0 (empty on error).
QByteArray readHead(int fd);
// The text of the symlink at `path` (empty on error or when it does not fit 4 KiB).
QByteArray linkText(const QString &path);
// What a file of `size` bytes takes on disk: whole 4 KiB blocks, at least one.
qint64 onDiskBytes(qint64 size);
// Byte-for-byte comparison of the open source file with the prefix file `rel`, opened without following symlinks.
bool sameContent(int sourceFd, const QString &prefix, const QString &rel);

// Reads the volume and the prefix and writes nothing: this is the dry run and the size estimate.
// `only` limits the walk to the named top-level framework bundles (base names without ".framework", exact match, in
// Frameworks and PrivateFrameworks alike); bundles nested inside a named one come with it. A name that matches no bundle
// fails the plan and is listed in the error. Every other rule applies unchanged.
bool buildPlan(const QString &volume, const QString &prefix, Plan *plan, QString *error, const Cancelled &cancelled = {},
               const QStringList &only = {});

// Drops what the runtime tree (LauncherCore::runtimeTree) already has from the plan and its totals.
void excludeRuntime(Plan *plan, const QString &runtimeTree);
// The `shadowing` entries as text, empty when there are none.
QString shadowReport(const Plan &plan);

struct Result {
    int files = 0, directories = 0, symlinks = 0;
    int reflinked = 0;  // files that were cloned instead of copied
    int appeared = 0;   // entries that showed up in the prefix after the plan was made and were left alone
    quint64 bytes = 0; // sum of the lengths of the files written
};
using Progress = std::function<void(int done, int total)>;
// Creates what `plan` lists. Refuses when the free space is short. Stops with an error when cancelled or on the first
// failure; running it again resumes, because every file is written under a temporary name and renamed into place.
bool applyPlan(const QString &volume, const QString &prefix, const QString &runtimeTree, const Plan &plan, Result *result, QString *error,
               const Progress &progress = {}, const Cancelled &cancelled = {});

QString formatBytes(quint64 bytes);
// Human-readable plan: sizes, counts, free space, the skipped Mach-O count and the first conflicts and refusals.
QString summarize(const Plan &plan);
// The parts of the summary that do not depend on what was scanned: the "To copy" and "Already present" lines, and the
// conflicts, refused items and free space.
QString summarizeCopy(const Plan &plan);
// One line per required conflict: "Conflict: <path> exists and differs; not replaced"; empty when there is none.
QString requiredConflictMessages(const Plan &plan);
QString summarizeIssues(const Plan &plan);
}
