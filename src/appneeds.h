// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "systemresources.h"
#include <QList>
#include <QString>

// What a Mac app was missing according to its own output. The output is untrusted: an app can print anything.
namespace AppNeeds {
struct Finding {
    enum Kind { Library, Framework, Data };
    Kind kind;
    QString name;            // install name, framework name or known-need name, as printed
    QString referencedFrom;  // Library only
    QString reason;          // Library only: dyld's "Reason:", empty when none was printed
    bool wrongArch = false;  // Library only
    QString evidence;        // the log line that matched
};
// A log line that stands for data the line itself does not name.
struct KnownNeed {
    QString line;
    SystemResources::Resource resource;
};
const QList<KnownNeed> &knownNeeds();

// Every match in order, repeats included. The two resource-log formats the README mentions are not read: no real sample yet.
QList<Finding> parseLog(const QString &text);

constexpr qint64 kMaxLogBytes = qint64(8) << 20; // a longer log is read from its end
constexpr int kMaxItems = 64;
constexpr int kMaxFindings = 512; // looked at before the list is cut to kMaxItems
constexpr qint64 kMaxCacheListBytes = qint64(16) << 20;

struct Request {
    QString prefix, app;  // app: the bundle, below the prefix or absolute
    QString runtimeTree;  // LauncherCore::runtimeTree
    QString volume;       // may be empty or unusable: outstanding items then say so
    QString log;          // empty: only `earlier` is looked at
    QList<Finding> earlier; // asked about before; looked at ahead of the log
};
// Text from a log, a file or a path, safe to show: printable characters only, at most `max` of them.
QString printable(const QString &text, int max = 300);
// The file an install name stands for on the volume, relative to it: a regular file whose resolved path is still in a
// system library folder of the volume. Empty otherwise.
QString volumeLibrary(const QString &volume, const QString &installName);
// status: available (on the volume), present (in the prefix), runtime (Darling's own, never imported), wrong_arch,
// load_failed, cache_only (listed in the dyld cache), not_on_volume, volume_unavailable, unmapped, conflict (something
// else is in the way), check_failed. Only present is not outstanding.
struct Item {
    QString kind, name, guestPath, status, evidence, detail; // kind: library, framework-resources or data
};
struct Report {
    bool volumeAvailable = false, logTruncated = false, itemsTruncated = false;
    QList<Item> items; // no control characters in any field
    // Nothing outstanding, and nothing left unread.
    bool satisfied() const;
};
// Reads only. False, with a stable `code`, when no answer can be given: bad-prefix, missing-binary, no-runtime,
// unreadable-log or check-failed (volume and prefix are not separate). An empty report is never the result of one of these.
bool check(const Request &request, Report *report, QString *code, QString *error);
}
