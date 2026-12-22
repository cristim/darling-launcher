// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QJsonValue>
#include <QMap>
#include <QString>
#include <QVector>
#include <atomic>
#include <functional>
#include <sys/stat.h>

// File manifest of a runtime or a prefix: a no-follow scan and its on-disk form.
namespace Manifest {
enum class Type { File, Directory, Link, Other };
enum class Class { None, App, Library, Runtime, Other };
// Whether an overlay marker (opaque, redirect, metacopy) is on a directory or file. There is no "not set": a setuid
// Darling writes trusted.overlay.*, which only root can read.
enum class Marker { Set, Unknown };
struct Entry {
    QByteArray path;   // relative to the scanned root, raw bytes, '/' separated
    quint32 mode = 0;  // st_mode, file type bits included
    quint32 uid = 0;
    qint64 size = 0;
    qint64 mtimeNs = 0, ctimeNs = 0;
    quint64 inode = 0, rdev = 0; // a whiteout is a character device with rdev 0
    QByteArray sha256; // hex; empty when no hash was asked for
    QByteArray target; // links only
    QMap<QByteArray, QByteArray> overlay; // user.overlay.* values by name without that prefix
    Class cls = Class::None;
    QJsonValue neededBy = QJsonValue::Undefined; // reserved: preserved, unused
    Marker marker(const QByteArray &name) const { return overlay.contains(name) ? Marker::Set : Marker::Unknown; }
    Type type() const {
        return S_ISREG(mode) ? Type::File : S_ISDIR(mode) ? Type::Directory : S_ISLNK(mode) ? Type::Link : Type::Other;
    }
};
struct Problem {
    QByteArray path;
    QString reason;
};
// Receives entries in manifest order; returning false stops the producer.
using Sink = std::function<bool(const Entry &)>;

struct ScanOptions {
    std::function<bool(const QByteArray &path)> skip; // true: neither recorded nor entered
    std::function<bool(const Entry &)> wantHash;      // gets the stat fields; unset hashes every regular file
    const std::atomic<bool> *cancel = nullptr;
    // test seams
    std::function<void(const QByteArray &path)> beforeOpen, duringHash;
    std::function<void(const QByteArray &path, struct statx &)> afterStatx;
};
// Walks root (the only path resolved through symlinks) by descriptor without following links or leaving its
// mount. The tree must not change meanwhile: the caller guarantees it (a prefix must be stopped). A directory changed
// while it or its subtree is read fails the scan, but an entry moved ahead of the walk can still be missed. An entry that cannot be read completely and unchanged goes to *problems, the walk continues, and the
// result is false, so a partial scan is never saved.
bool scan(const QString &root, const ScanOptions &options, const Sink &sink, QVector<Problem> *problems, QString *error);

// Atomically writes <root>/<relPath> (mode 0600) from whatever `produce` sends to its sink, typically scan().
// Nothing is replaced when produce returns false. *sha256 is the digest of the file written.
bool save(const QString &root, const QString &relPath, const std::function<bool(const Sink &)> &produce,
          QString *error, QByteArray *sha256 = nullptr);
// Streams a saved manifest. Entries are provisional until this returns true: damage can show only at the end.
bool load(const QString &root, const QString &relPath, const Sink &sink, QString *error, QByteArray *sha256 = nullptr);
// What of an entry was shipped (path, type, mode, content, link target, attributes) and not when or where it was
// unpacked: the sha256 of these, in manifest order, is the same after a new install of the same archives.
QByteArray shipped(const Entry &e);
// Empty when <tree> still is what the manifest <root>/<relPath> says, and that manifest's shipped() digest is <sha256>;
// else the first difference found, or why that cannot be told. A file is hashed again (counted in *rehashed) only
// when its size, times or inode differ, and then differs only if its content, type or mode does. Differing attributes
// count too; the root's own mode is not recorded. Setting *cancel ends the check, which then reports that.
QString changes(const QString &tree, const QString &root, const QString &relPath, const QByteArray &sha256,
                int *rehashed = nullptr, const std::atomic<bool> *cancel = nullptr);
}
