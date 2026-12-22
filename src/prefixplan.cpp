// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixplan.h"
#include <utility>

namespace {
// Darling or the launcher writes these again at every start.
const char *const kStartFiles[] = {"private/etc/passwd", "private/etc/master.passwd", "private/etc/group",
                                   "Library/Preferences/.GlobalPreferences.plist"};
using Manifest::Entry;
using Manifest::Type;
bool fileOrLink(const Entry &e) { return e.type() == Type::File || e.type() == Type::Link; }
// Same type, mode and content. A file that was not hashed is the same as nothing.
bool same(const Entry &e, const PrefixPlan::Shipped &s) {
    if (e.mode != s.mode) return false;
    if (e.type() == Type::Directory) return true;
    const QByteArray content = e.type() == Type::Link ? e.target : e.sha256;
    return fileOrLink(e) && !content.isEmpty() && content == s.content;
}
bool whiteout(const Entry &e) { return (S_ISCHR(e.mode) && e.rdev == 0) || e.overlay.contains("whiteout"); }
}

namespace PrefixPlan {
bool needsHash(const Entry &e, const Runtime &from, const Runtime &to) {
    const auto may = [&](const Runtime &runtime) {
        const auto at = runtime.constFind(e.path);
        return at != runtime.cend() && at->mode == e.mode;
    };
    return may(from) || may(to);
}

Table::Table(const Runtime &from, const Runtime &to, const Imports &imports, bool markersReadable, qint64 listLimit)
    : from(from), to(to), imports(imports), markersReadable(markersReadable), listLimit(listLimit) {}

bool Table::below(const QByteArray &path, const QList<QByteArray> &roots) const {
    for (const QByteArray &root : roots)
        if (path == root || path.startsWith(root + '/')) return true;
    return false;
}

void Table::put(Item item) {
    ++result.counts[int(item.rule)];
    if (item.markersUnknown) ++result.held;
    if (!item.move) result.keptCount += item.entries;
    if (item.blocking) result.blocking.append(item);
    else if (item.move) result.moves.append(item);
    else if (item.rule == Rule::VarTmp || item.rule == Rule::Directory || (item.rule == Rule::Import && !item.newShips)) return;
    else if (result.kept.size() < listLimit) result.kept.append(item);
    else ++result.keptOmitted;
}

void Table::add(Entry e) {
    ++result.scanned;
    if (!tree.isEmpty()) {
        if (e.path.startsWith(tree.first().path + '/')) {
            tree.append(std::move(e));
            if (tree.last().type() != Type::Directory) closeTree(false);
            return;
        }
        closeTree(true);
    }
    // Entries arrive parent first, so what is not above this one is finished.
    while (!opaque.isEmpty() && !e.path.startsWith(opaque.last() + '/')) opaque.removeLast();
    const auto now = to.constFind(e.path);
    if (e.type() == Type::Directory && now != to.cend() && !S_ISDIR(now->mode) && e.path != "var" && e.path != "tmp"
        && opaque.isEmpty() && !below(e.path, imports.apps) && !below(e.path, imports.libraries)) {
        tree.append(std::move(e));
        return;
    }
    classify(e);
}

void Table::closeTree(bool directoryOnly) {
    const QVector<Entry> entries = std::exchange(tree, {});
    bool movable = directoryOnly;
    for (const Entry &e : entries)
        movable = movable && e.marker("opaque") != Manifest::Marker::Set && !below(e.path, imports.apps)
                  && !below(e.path, imports.libraries);
    if (movable) {
        Item item{entries.first().path, Rule::EmptyTree, entries.first().mode};
        item.entries = entries.size();
        item.move = markersReadable;
        item.markersUnknown = item.blocking = !markersReadable;
        put(item);
        return;
    }
    put({entries.first().path, Rule::FilledDirectory, entries.first().mode, false, true});
    if (entries.first().marker("opaque") == Manifest::Marker::Set) opaque.append(entries.first().path);
    // What was held back is judged entry by entry, as any other.
    result.scanned -= entries.size() - 1;
    for (int i = 1; i < entries.size(); ++i) add(entries[i]);
}

void Table::classify(const Entry &e) {
    const auto old = from.constFind(e.path), now = to.constFind(e.path);
    const bool inOld = old != from.cend(), inNew = now != to.cend();
    const bool nowDirectory = inNew && S_ISDIR(now->mode), isDirectory = e.type() == Type::Directory;
    Item item{e.path, Rule::Unknown, e.mode};
    const auto decide = [&] {
        if (e.path == "var" || e.path == "tmp") return Rule::VarTmp;
        if (below(e.path, imports.apps) || below(e.path, imports.libraries)) {
            item.newShips = inNew;
            return Rule::Import;
        }
        if (fileOrLink(e) && inNew && same(e, *now)) return Rule::SameAsNew;
        if (!opaque.isEmpty()) return Rule::Opaque;
        for (const char *name : kStartFiles)
            if (e.path == name) return Rule::LauncherFile;
        if (whiteout(e) && inNew) return Rule::Whiteout;
        // Trees that can move never reach this: see add().
        if (isDirectory) return inNew && !nowDirectory ? Rule::FilledDirectory : Rule::Directory;
        if (fileOrLink(e) && inOld && same(e, *old) && inNew && !nowDirectory) return Rule::Stale;
        if (fileOrLink(e) && nowDirectory) return Rule::HidesDirectory;
        if ((inOld || inNew) && !(inOld && same(e, *old))) return Rule::ChangedSystemFile;
        return Rule::Unknown;
    };
    item.rule = decide();
    item.blocking = item.rule == Rule::Whiteout || item.rule == Rule::FilledDirectory || item.rule == Rule::HidesDirectory
                    || item.rule == Rule::ChangedSystemFile;
    if (item.rule == Rule::Stale) {
        // The root of a prefix cannot be opaque; any directory in it can.
        item.move = markersReadable || !e.path.contains('/');
        item.markersUnknown = item.blocking = !item.move;
    }
    put(item);
    if (isDirectory && e.marker("opaque") == Manifest::Marker::Set) opaque.append(e.path);
}

Result Table::finish() {
    while (!tree.isEmpty()) closeTree(true);
    return std::move(result);
}
}
