// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "frameworkresources.h"
#include <QList>
#include <QString>
#include <QStringList>

// Imports single macOS system resource paths that are data, not code, from the mounted macOS volume into the prefix,
// for example the compiled asset catalog bundle that SwiftUI looks up. The list is the table below: adding a resource is
// one line. The files are copied byte for byte (content, directories, symlinks, permission bits) and never parsed or
// changed. The planner and the copy are the framework resource ones (frameworkresources.h): the same free-space check,
// reflink, resumable temporary names, progress and "an existing different file is never replaced".
// Never followed: a symlink in the source that is absolute, dangling or leaves the resource, nor a symlink in the prefix.
// Executable code (Mach-O, "#!", compiled GPU code or AppleScript, by magic) is refused, not copied.
namespace SystemResources {
// A symlink the import creates in the prefix next to the copied data, for example a framework's Versions/Current.
struct Link {
    QString path;   // relative to the prefix root
    QString target; // stored verbatim: relative, and its resolved path stays inside the directory that holds the link
};
struct Resource {
    QString name;        // short name for --only and messages
    QString source;      // relative to the macOS system root (the volume)
    QString destination; // relative to the prefix root (the guest root)
    bool required;       // a missing required source fails the plan; a missing optional one is reported and skipped
    QList<Link> links = {}; // created once per plan (entries that declare the same link share it); a different existing link is a conflict
};
// The built-in table.
const QList<Resource> &resources();

// Reads the volume and the prefix and writes nothing: the dry run and the size estimate. `only` names table entries
// (exact match; a name that is not in the table fails). `table` replaces the built-in one, for tests.
// Fails with a message that names the path when a required source is missing, when a source or destination is not a
// plain relative path (so it would leave the volume or the prefix), when a source or destination parent is a symlink,
// or when something inside a required resource is refused. Apply the plan with FrameworkResources::applyPlan.
bool buildPlan(const QString &volume, const QString &prefix, FrameworkResources::Plan *plan, QString *error,
               const QStringList &only = {}, const QList<Resource> &table = resources(),
               const FrameworkResources::Cancelled &cancelled = {});

// Human-readable plan: sizes, counts, conflicts, refused items and free space.
QString summarize(const FrameworkResources::Plan &plan);

// Validates a symlink entry: plain relative path inside the prefix with a relative target confined to its parent directory.
bool validateLink(const QString &name, const Link &link, QString *error);
bool sameResource(const Resource &a, const Resource &b);
int findResource(const QList<Resource> &table, const Resource &resource);

// Ways to add resources without recompiling. Every path is an absolute macOS path below /System, /Library, /usr or
// /private with at least three components; it is imported from and to the same relative path, and it is required.
// `relative` receives the path below the root. The error names the allowed roots.
bool parseGuestPath(const QString &absolute, QString *relative, QString *error);
bool adHocResource(const QString &absolute, Resource *resource, QString *error);
// One path per line; blank lines and lines starting with '#' are ignored; a bad line fails with its line number.
bool parseListFile(const QByteArray &text, QList<Resource> *resources, QString *error);
// The default list file: <config dir>/darling-launcher/system-resources.txt. A missing file is an empty list.
QString listFilePath();
bool loadListFile(const QString &file, QList<Resource> *resources, QString *error);
// Validates the path and appends it to the list file (creating it); a path already listed is not added twice.
bool appendToListFile(const QString &file, const QString &absolute, QString *error);
}
