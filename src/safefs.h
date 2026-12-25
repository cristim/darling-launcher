// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <functional>
#include <sys/types.h>

// Writes below a prefix that the guest can modify. Every path component is opened with
// O_NOFOLLOW|O_DIRECTORY from a held descriptor, so a component swapped for a symlink after it was
// opened cannot redirect a write. `root` itself is opened following symlinks (it is the prefix the user chose).
namespace SafeFs {
// Owns a descriptor and closes it.
struct Fd {
    int fd;
    explicit Fd(int f = -1) : fd(f) {}
    ~Fd();
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int release() { const int f = fd; fd = -1; return f; }
};
// Every name in an open folder but . and .., as raw bytes (Qt's listings drop names that are not valid UTF-8).
// False when the folder could not be read to the end.
bool listDir(int fd, QList<QByteArray> *names);
struct TreeEntry { QByteArray rel; mode_t mode; qint64 size; };
// Everything below dir, links not followed. `unlisted` gets the folders, relative to dir ("" is dir itself), that
// could not be listed completely. A missing dir is empty.
QList<TreeEntry> listTree(const QString &dir, QList<QByteArray> *unlisted);
// False for a name a QString would change: bytes that are not UTF-8, or a leading byte order mark it drops.
bool roundTrips(const QByteArray &name);
// The name itself, or with every byte outside printable ASCII as \xNN when it does not round-trip.
QString printableName(const QByteArray &name);
// Reads exactly len bytes at off; false on error or end of file.
bool preadFull(int fd, char *buf, qint64 len, qint64 off);
struct Hooks {
    std::function<void()> afterDirsOpened; // test seam: runs after the directory chain is held, before the file is created
};
// Atomic write via O_EXCL temp file + renameat. Without `replace` an existing destination is refused.
bool writeFile(const QString &root, const QString &relPath, const QByteArray &data, mode_t fileMode, mode_t dirMode,
               bool replace, QString *error, const Hooks &hooks = {});
// writeFile for content produced in pieces. A sink returns false once a write failed. If `produce` returns false the
// destination is left untouched and the producer's own error stands.
using Sink = std::function<bool(const QByteArray &data)>;
using Producer = std::function<bool(const Sink &)>;
bool writeStream(const QString &root, const QString &relPath, mode_t fileMode, mode_t dirMode, bool replace,
                 const Producer &produce, QString *error, const Hooks &hooks = {});
// A missing file or directory chain is not an error: *exists is false. A non-regular or oversized file is, and with
// singleLink also one that has another hard link.
bool readFile(const QString &root, const QString &relPath, qint64 maxBytes, QByteArray *data, bool *exists, QString *error,
              bool singleLink = false);
// Renames a file within one directory (replacing the target unless noReplace); the directory is reached without following symlinks.
bool renameInDir(const QString &root, const QString &dirRelPath, const QString &from, const QString &to, QString *error,
                 bool noReplace = false);
// Opens a regular file for reading (no symlink in any component, no FIFO/device); returns the descriptor or -1. *size is its length.
int openRead(const QString &root, const QString &relPath, qint64 *size, QString *error);
// Opens a regular file for reading and writing (a resumed copy re-reads what it wrote) without following symlinks, creating missing directories with dirMode.
// Without `resume` the file must not exist (O_EXCL). With it an existing regular file is kept and *existingSize reports
// its length, so a copy can continue; a new file has size 0. Returns the descriptor or -1.
int openWrite(const QString &root, const QString &relPath, mode_t fileMode, mode_t dirMode, bool resume,
              qint64 *existingSize, QString *error);
// Creates relPath and any missing parents (dirMode) without following a symlink; an existing real directory is success.
bool ensureDirectory(const QString &root, const QString &relPath, mode_t dirMode, QString *error);
// Creates the symlink relPath -> target (stored verbatim) after creating missing parents. An existing symlink with the same
// target is success; anything else at relPath is refused.
bool symlinkAt(const QString &root, const QString &relPath, const QString &target, mode_t dirMode, QString *error);
// Succeeds only for a directory owned by this user with no group or other permission bits.
bool checkPrivateDir(const QString &root, const QString &relPath, QString *error);
// Unlinks a file (never a directory, never through a symlinked parent). Already absent is success.
bool removeFile(const QString &root, const QString &relPath, QString *error);
// Removes an empty directory (never through a symlinked parent). Already absent is success.
bool removeDirectory(const QString &root, const QString &relPath, QString *error);
// removeTree of root/relPath, the folders on the way opened without following links.
bool removeBelow(const QString &root, const QString &relPath, QString *error);
// Adds up the disk usage below the folder dirFd, never following a symlink or leaving `device`; with erase it also deletes.
// `keep` names an entry directly in dirFd to leave alone.
bool walkTree(int dirFd, dev_t device, bool erase, qint64 *bytes, QString *error, const char *keep = nullptr);
// Removes parentFd/name (file, link or whole tree) under the same rules, on parentFd's filesystem only. `last` names an entry
// of the tree that is deleted after everything else. Already absent is success.
bool removeTree(int parentFd, const char *name, QString *error, const char *last = nullptr);
// Removes the folders in dir whose names start with `prefix`, this user's and untouched for a day: what a process that
// died left behind. A younger one may be that of a second launcher.
void removeStale(const QString &dir, const char *prefix);
// flock(LOCK_EX|LOCK_NB) on a regular file; returns the descriptor (close it to unlock) or -1. *busy says the failure
// is another holder; any other failure names the system's reason.
int lockFile(const QString &root, const QString &relPath, mode_t dirMode, QString *error, bool *busy = nullptr);
// The same with LOCK_SH: any number of these hold together, and none beside lockFile().
int lockFileShared(const QString &root, const QString &relPath, mode_t dirMode, QString *error, bool *busy = nullptr);
}
