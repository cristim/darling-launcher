// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "manifest.h"
#include "prefixstate.h"
#include <QHash>
#include <unistd.h>
#include <array>
#include <functional>

// The dry run of a prefix update: what of a prefix would be moved away as an old copy of Darling's own files, what
// stays and what blocks the update. Nothing here writes.
namespace PrefixPlan {
// The rows of the decision table, first match wins. LauncherFile is what the launcher or a start itself writes.
enum class Rule { VarTmp = 1, Import, SameAsNew, Opaque, LauncherFile, Whiteout, EmptyTree, FilledDirectory, Directory,
                  Stale, HidesDirectory, ChangedSystemFile, Unknown };
constexpr int kRules = 13;
struct Item {
    QByteArray path;
    Rule rule;
    quint32 mode = 0;
    bool move = false, blocking = false;
    bool newShips = false; // an imported app or library the new runtime has a file for
    bool markersUnknown = false; // held back: a directory on the way may be opaque
    qint64 entries = 1; // of a whole tree
};
// One shipped entry. content is the sha256 of a file or the target of a link.
struct Shipped { quint32 mode = 0; QByteArray content; };
using Runtime = QHash<QByteArray, Shipped>;
struct Imports {
    QList<QByteArray> apps, libraries; // relative paths; each covers what is below it
};
struct Result {
    QVector<Item> blocking, moves, kept;
    // In entries, a whole tree with all of its own, as are counts: scanned = moved + blocking + kept.
    qint64 scanned = 0, keptCount = 0, held = 0;
    qint64 keptOmitted = 0; // kept entries that would be listed and are beyond the limit
    std::array<qint64, kRules + 1> counts{}; // by rule
};
// Whether the content of this file is needed to decide about it.
bool needsHash(const Manifest::Entry &e, const Runtime &from, const Runtime &to);

// Whether the file of this entry of <prefix> is still the scanned one and begins as the certificate import's cert.pem.
bool generatedCertPem(const QString &prefix, const Manifest::Entry &e);

// Takes the entries of a prefix in manifest order.
class Table {
public:
    // markersReadable: the prefix is proven never to have had a trusted.overlay.* marker, which cannot be read here.
    // generated: asked about a cert.pem only; unset counts as no.
    Table(const Runtime &from, const Runtime &to, const Imports &imports, bool markersReadable, qint64 listLimit,
          std::function<bool(const Manifest::Entry &)> generated = {});
    void add(Manifest::Entry e);
    Result finish();
private:
    void classify(const Manifest::Entry &e);
    void put(Item item);
    void closeTree(bool directoryOnly);
    bool below(const QByteArray &path, const QList<QByteArray> &roots) const;
    const Runtime &from, &to;
    const Imports &imports;
    const bool markersReadable;
    const qint64 listLimit;
    const std::function<bool(const Manifest::Entry &)> generated;
    Result result;
    QList<QByteArray> opaque; // opaque directories above the current entry
    QVector<Manifest::Entry> tree; // a directory where the new runtime has a non-directory, and what follows below it
};

struct Request {
    QString prefix, from, to; // from and to are nightly ids; from may be empty when the record says it
    qint64 listLimit = 100000;
    // test seams
    qint64 minFreeBytes = qint64(256) << 20;
    uint uid = ::getuid();
    PrefixState::ProcFs *procFs = nullptr;
    std::function<void(bool scanned)> atScan; // before and after the prefix is scanned
};
struct Plan {
    QString from, to;
    QString record; // what the record holds when that is no nightly; empty when it names one or there is none
    bool markersReadable = false;
    Result result;
};
// Reads the prefix, both runtimes and the record, and writes nothing. False with *error when the prefix cannot be
// updated or something needed to decide is unknown. *error may hold names chosen by the guest.
bool make(const Request &request, Plan *plan, QString *error);
}
