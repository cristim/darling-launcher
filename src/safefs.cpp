// SPDX-License-Identifier: GPL-3.0-or-later
#include "safefs.h"
#include "core.h"
#include <QFile>
#include <QRandomGenerator>
#include <QStringList>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using SafeFs::Fd;
QString sysError(const QString &what) { return what + ": " + QString::fromLocal8Bit(strerror(errno)); }

// Opens root then each component of `dirs` without following symlinks. *missing is set (and -1 returned
// without an error) when a component does not exist and create is off.
int openDirs(const QString &root, const QStringList &dirs, bool create, mode_t dirMode, bool *missing, QString *error) {
    if (missing) *missing = false;
    int cur = ::open(QFile::encodeName(root).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    // never the absolute path: errors reach logs and the MCP server
    if (cur < 0) { fail(error, sysError("Cannot open the base directory")); return -1; }
    for (const QString &name : dirs) {
        const QByteArray n = name.toUtf8();
        const auto openNext = [&] { return ::openat(cur, n.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); };
        int next = openNext();
        if (next < 0 && errno == ENOENT && create) {
            if (::mkdirat(cur, n.constData(), dirMode) != 0 && errno != EEXIST) { fail(error, sysError("Cannot create " + name)); ::close(cur); return -1; }
            next = openNext();
        }
        const int err = errno;
        ::close(cur);
        if (next < 0) {
            errno = err;
            if (err == ENOENT && missing) *missing = true; else fail(error, sysError("Refusing path component " + name));
            return -1;
        }
        cur = next;
    }
    return cur;
}
bool split(const QString &relPath, QStringList *dirs, QString *leaf, QString *error) {
    if (relPath.contains(QChar(0)) || !LauncherCore::confinedRelative(relPath)) return fail(error, "Path is not confined: " + relPath);
    *dirs = relPath.split('/'); *leaf = dirs->takeLast();
    return true;
}
int openLocked(const QString &root, const QString &relPath, mode_t dirMode, int operation, QString *error, bool *busy) {
    if (busy) *busy = false;
    QStringList dirs; QString leaf;
    if (!split(relPath, &dirs, &leaf, error)) return -1;
    Fd dir(openDirs(root, dirs, true, dirMode, nullptr, error));
    if (dir.fd < 0) return -1;
    Fd file(::openat(dir.fd, leaf.toUtf8().constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    struct stat st;
    if (file.fd < 0 || ::fstat(file.fd, &st) != 0) { fail(error, sysError("Cannot open lock file " + relPath)); return -1; }
    if (!S_ISREG(st.st_mode)) { fail(error, "Cannot open lock file " + relPath + ": not a regular file"); return -1; }
    if (::flock(file.fd, operation | LOCK_NB) != 0) {
        const bool held = errno == EWOULDBLOCK;
        if (busy) *busy = held;
        fail(error, held ? "Another launcher process holds " + relPath : sysError("Cannot lock " + relPath));
        return -1;
    }
    return file.release();
}
}

namespace SafeFs {
Fd::~Fd() { if (fd >= 0) ::close(fd); }

bool listDir(int fd, QList<QByteArray> *names) {
    const int copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    DIR *dir = copy >= 0 ? ::fdopendir(copy) : nullptr;
    if (!dir) { if (copy >= 0) ::close(copy); return false; }
    ::rewinddir(dir);
    errno = 0;
    while (const dirent *e = ::readdir(dir)) { const QByteArray n(e->d_name); if (n != "." && n != "..") *names << n; }
    const bool complete = errno == 0;
    ::closedir(dir);
    return complete;
}
static void walk(int parent, const QByteArray &name, const QByteArray &rel, int depth, QList<TreeEntry> *out, QList<QByteArray> *unlisted) {
    const Fd fd(::openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.fd < 0) { if (depth || errno != ENOENT) *unlisted << rel; return; }
    QList<QByteArray> names;
    bool complete = depth < 64 && listDir(fd.fd, &names);
    for (const QByteArray &n : names) {
        struct stat st {};
        if (::fstatat(fd.fd, n.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) { complete = false; continue; }
        const QByteArray child = rel.isEmpty() ? n : rel + '/' + n;
        *out << TreeEntry{child, st.st_mode, st.st_size};
        if (S_ISDIR(st.st_mode)) walk(fd.fd, n, child, depth + 1, out, unlisted);
    }
    if (!complete) *unlisted << rel;
}
QList<TreeEntry> listTree(const QString &dir, QList<QByteArray> *unlisted) {
    QList<TreeEntry> out;
    walk(AT_FDCWD, QFile::encodeName(dir), {}, 0, &out, unlisted);
    return out;
}
bool roundTrips(const QByteArray &name) { return QFile::encodeName(QFile::decodeName(name)) == name; }
QString printableName(const QByteArray &name) {
    if (roundTrips(name)) return QFile::decodeName(name);
    QString out;
    for (const char c : name) out += c >= 0x20 && c < 0x7f ? QString(QChar::fromLatin1(c)) : QString("\\x%1").arg(uint(uchar(c)), 2, 16, QChar('0'));
    return out;
}
bool preadFull(int fd, char *buf, qint64 len, qint64 off) {
    for (qint64 got = 0; got < len;) {
        const ssize_t n = ::pread(fd, buf + got, size_t(len - got), off + got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        got += n;
    }
    return true;
}

bool writeStream(const QString &root, const QString &relPath, mode_t fileMode, mode_t dirMode, bool replace,
                 const Producer &produce, QString *error, const Hooks &hooks) {
    QStringList dirs; QString leaf;
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, true, dirMode, nullptr, error));
    if (dir.fd < 0) return false;
    if (hooks.afterDirsOpened) hooks.afterDirsOpened();
    const QByteArray name = leaf.toUtf8();
    // fixed length: a temp name derived from a 255-byte leaf would exceed NAME_MAX
    const QByteArray tmp = ".tmp." + QByteArray::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, '0');
    Fd file(::openat(dir.fd, tmp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, fileMode));
    if (file.fd < 0) return fail(error, sysError("Cannot create temporary file for " + relPath));
    bool written = ::fchmod(file.fd, fileMode) == 0;
    const Sink sink = [&](const QByteArray &data) {
        for (qint64 off = 0; written && off < data.size();) {
            const ssize_t n = ::write(file.fd, data.constData() + off, size_t(data.size() - off));
            if (n < 0 && errno == EINTR) continue;
            written = n > 0; off += n;
        }
        return written;
    };
    const bool produced = !written || produce(sink);
    bool ok = produced && written && ::fsync(file.fd) == 0;
    if (ok) ok = replace ? ::renameat(dir.fd, tmp.constData(), dir.fd, name.constData()) == 0
                         : ::renameat2(dir.fd, tmp.constData(), dir.fd, name.constData(), RENAME_NOREPLACE) == 0;
    if (!ok) {
        const QString msg = sysError("Cannot write " + relPath);
        ::unlinkat(dir.fd, tmp.constData(), 0);
        return produced || !written ? fail(error, msg) : false; // else the producer reported its own reason
    }
    ::fsync(dir.fd);
    return true;
}

bool writeFile(const QString &root, const QString &relPath, const QByteArray &data, mode_t fileMode, mode_t dirMode,
               bool replace, QString *error, const Hooks &hooks) {
    return writeStream(root, relPath, fileMode, dirMode, replace, [&](const Sink &sink) { return sink(data); }, error, hooks);
}

bool readFile(const QString &root, const QString &relPath, qint64 maxBytes, QByteArray *data, bool *exists, QString *error,
              bool singleLink) {
    QStringList dirs; QString leaf; bool missing = false;
    *exists = false; data->clear();
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, false, 0, &missing, error));
    if (dir.fd < 0) return missing;
    Fd file(::openat(dir.fd, leaf.toUtf8().constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.fd < 0) return errno == ENOENT ? true : fail(error, sysError("Cannot open " + relPath));
    struct stat st;
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode)) return fail(error, relPath + " is not a regular file");
    if (singleLink && st.st_nlink != 1) return fail(error, relPath + " has more than one hard link");
    if (st.st_size > maxBytes) return fail(error, relPath + " is too large");
    QByteArray buf(int(st.st_size), Qt::Uninitialized);
    for (qint64 off = 0; off < buf.size();) {
        const ssize_t n = ::read(file.fd, buf.data() + off, size_t(buf.size() - off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail(error, sysError("Cannot read " + relPath));
        off += n;
    }
    *data = buf; *exists = true;
    return true;
}

bool renameInDir(const QString &root, const QString &dirRelPath, const QString &from, const QString &to, QString *error,
                 bool noReplace) {
    QStringList dirs; QString leaf;
    if (!split(dirRelPath + "/x", &dirs, &leaf, error) || from.contains('/') || to.contains('/')) return fail(error, "Bad rename request");
    Fd dir(openDirs(root, dirs, false, 0, nullptr, error));
    if (dir.fd < 0) return false;
    const int rc = noReplace ? ::renameat2(dir.fd, from.toUtf8().constData(), dir.fd, to.toUtf8().constData(), RENAME_NOREPLACE)
                             : ::renameat(dir.fd, from.toUtf8().constData(), dir.fd, to.toUtf8().constData());
    if (rc != 0) return fail(error, sysError("Cannot rename " + from));
    ::fsync(dir.fd);
    return true;
}

bool removeFile(const QString &root, const QString &relPath, QString *error) {
    QStringList dirs; QString leaf; bool missing = false;
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, false, 0, &missing, error));
    if (dir.fd < 0) return missing;
    if (::unlinkat(dir.fd, leaf.toUtf8().constData(), 0) != 0 && errno != ENOENT) return fail(error, sysError("Cannot remove " + relPath));
    ::fsync(dir.fd);
    return true;
}

bool removeDirectory(const QString &root, const QString &relPath, QString *error) {
    QStringList dirs; QString leaf; bool missing = false;
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, false, 0, &missing, error));
    if (dir.fd < 0) return missing;
    if (::unlinkat(dir.fd, leaf.toUtf8().constData(), AT_REMOVEDIR) != 0 && errno != ENOENT) return fail(error, sysError("Cannot remove directory " + relPath));
    return true;
}

bool removeBelow(const QString &root, const QString &relPath, QString *error) {
    QStringList dirs; QString leaf; bool missing = false;
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, false, 0, &missing, error));
    if (dir.fd < 0) return missing;
    return removeTree(dir.fd, leaf.toUtf8().constData(), error);
}

bool walkTree(int dirFd, dev_t device, bool erase, qint64 *bytes, QString *error, const char *keep) {
    // a duplicate would share the read position, so a second walk would see nothing
    DIR *stream = ::fdopendir(::openat(dirFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!stream) return fail(error, sysError("Cannot list a folder"));
    QList<QByteArray> names;
    errno = 0;
    while (const dirent *entry = ::readdir(stream))
        if (qstrcmp(entry->d_name, ".") != 0 && qstrcmp(entry->d_name, "..") != 0 && (!keep || qstrcmp(entry->d_name, keep) != 0)) names << entry->d_name;
    const int readError = errno;
    ::closedir(stream);
    if (readError) { errno = readError; return fail(error, sysError("Cannot list a folder")); }
    for (const QByteArray &name : names) {
        const QString shown = QFile::decodeName(name);
        struct stat st;
        if (::fstatat(dirFd, name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return fail(error, sysError("Cannot inspect " + shown));
        if (st.st_dev != device) return fail(error, shown + " is on another filesystem");
        *bytes += qint64(st.st_blocks) * 512;
        const bool isDir = S_ISDIR(st.st_mode);
        if (isDir) {
            // archives may carry folders without write or even read permission
            if (erase && (st.st_mode & S_IRWXU) != S_IRWXU && ::fchmodat(dirFd, name.constData(), (st.st_mode & 07777) | S_IRWXU, AT_SYMLINK_NOFOLLOW) != 0)
                return fail(error, sysError("Cannot unlock " + shown));
            Fd child(::openat(dirFd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (child.fd < 0) return fail(error, sysError("Cannot open " + shown));
            if (!walkTree(child.fd, device, erase, bytes, error)) return false;
        }
        if (erase && ::unlinkat(dirFd, name.constData(), isDir ? AT_REMOVEDIR : 0) != 0) return fail(error, sysError("Cannot delete " + shown));
    }
    return true;
}

bool removeTree(int parentFd, const char *name, QString *error, const char *last) {
    const QString shown = QFile::decodeName(name);
    struct stat parent, st;
    if (::fstat(parentFd, &parent) != 0) return fail(error, sysError("Cannot inspect the parent of " + shown));
    if (::fstatat(parentFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT || fail(error, sysError("Cannot inspect " + shown));
    if (st.st_dev != parent.st_dev) return fail(error, shown + " is on another filesystem");
    if (!S_ISDIR(st.st_mode)) return ::unlinkat(parentFd, name, 0) == 0 || fail(error, sysError("Cannot delete " + shown));
    if ((st.st_mode & S_IRWXU) != S_IRWXU && ::fchmodat(parentFd, name, (st.st_mode & 07777) | S_IRWXU, AT_SYMLINK_NOFOLLOW) != 0)
        return fail(error, sysError("Cannot unlock " + shown));
    Fd dir(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (dir.fd < 0) return fail(error, sysError("Cannot open " + shown));
    qint64 bytes = 0;
    if (!walkTree(dir.fd, parent.st_dev, true, &bytes, error, last)) return false;
    if (last && ::unlinkat(dir.fd, last, 0) != 0 && errno != ENOENT) return fail(error, sysError("Cannot delete " + QFile::decodeName(last)));
    return ::unlinkat(parentFd, name, AT_REMOVEDIR) == 0 || fail(error, sysError("Cannot delete " + shown));
}

void removeStale(const QString &dir, const char *prefix) {
    const Fd fd(::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    QList<QByteArray> names;
    if (fd.fd < 0 || !listDir(fd.fd, &names)) return;
    for (const QByteArray &name : names) {
        struct stat info;
        if (!name.startsWith(prefix) || ::fstatat(fd.fd, name.constData(), &info, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || ::time(nullptr) - info.st_mtime < 24 * 3600) continue;
        QString ignored; // the next start tries again
        removeTree(fd.fd, name.constData(), &ignored);
    }
}
int lockFile(const QString &root, const QString &relPath, mode_t dirMode, QString *error, bool *busy) {
    return openLocked(root, relPath, dirMode, LOCK_EX, error, busy);
}

int lockFileShared(const QString &root, const QString &relPath, mode_t dirMode, QString *error, bool *busy) {
    return openLocked(root, relPath, dirMode, LOCK_SH, error, busy);
}

int openRead(const QString &root, const QString &relPath, qint64 *size, QString *error) {
    QStringList dirs; QString leaf; bool missing = false;
    if (!split(relPath, &dirs, &leaf, error)) return -1;
    Fd dir(openDirs(root, dirs, false, 0, &missing, error));
    if (dir.fd < 0) { if (missing) fail(error, "No such file: " + relPath); return -1; }
    Fd file(::openat(dir.fd, leaf.toUtf8().constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.fd < 0) { fail(error, sysError("Cannot open " + relPath)); return -1; }
    struct stat st;
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode)) { fail(error, relPath + " is not a regular file"); return -1; }
    if (size) *size = st.st_size;
    return file.release();
}

int openWrite(const QString &root, const QString &relPath, mode_t fileMode, mode_t dirMode, bool resume,
              qint64 *existingSize, QString *error) {
    QStringList dirs; QString leaf;
    if (!split(relPath, &dirs, &leaf, error)) return -1;
    Fd dir(openDirs(root, dirs, true, dirMode, nullptr, error));
    if (dir.fd < 0) return -1;
    const QByteArray name = leaf.toUtf8();
    Fd file(::openat(dir.fd, name.constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (resume ? 0 : O_EXCL), fileMode));
    if (file.fd < 0) { fail(error, sysError("Cannot open " + relPath + " for writing")); return -1; }
    struct stat st;
    if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode)) { fail(error, relPath + " is not a regular file"); return -1; }
    // A file planted by the guest (same uid, so uid alone proves little) can be a hard link to something else or carry loose modes.
    if (st.st_uid != ::geteuid()) { fail(error, relPath + " is not owned by this user"); return -1; }
    if (st.st_nlink != 1) { fail(error, relPath + " has more than one hard link"); return -1; }
    if (::fchmod(file.fd, fileMode) != 0) { fail(error, sysError("Cannot set the mode of " + relPath)); return -1; }
    if (existingSize) *existingSize = st.st_size;
    return file.release();
}

bool ensureDirectory(const QString &root, const QString &relPath, mode_t dirMode, QString *error) {
    QStringList dirs; QString leaf;
    if (!split(relPath + "/x", &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, true, dirMode, nullptr, error));
    return dir.fd >= 0;
}

bool symlinkAt(const QString &root, const QString &relPath, const QString &target, mode_t dirMode, QString *error) {
    QStringList dirs; QString leaf;
    if (!split(relPath, &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, true, dirMode, nullptr, error));
    if (dir.fd < 0) return false;
    const QByteArray name = leaf.toUtf8(), link = target.toUtf8();
    if (::symlinkat(link.constData(), dir.fd, name.constData()) == 0) return true;
    const int err = errno;
    char existing[4096];
    const ssize_t len = err == EEXIST ? ::readlinkat(dir.fd, name.constData(), existing, sizeof(existing)) : -1;
    if (len >= 0 && QByteArray(existing, int(len)) == link) return true;
    errno = err;
    return fail(error, sysError("Cannot create symlink " + relPath));
}

bool checkPrivateDir(const QString &root, const QString &relPath, QString *error) {
    QStringList dirs; QString leaf;
    if (!split(relPath + "/x", &dirs, &leaf, error)) return false;
    Fd dir(openDirs(root, dirs, false, 0, nullptr, error));
    if (dir.fd < 0) return false;
    struct stat st;
    if (::fstat(dir.fd, &st) != 0) return fail(error, sysError("Cannot stat " + relPath));
    if (st.st_uid != ::geteuid()) return fail(error, relPath + " is not owned by this user");
    if (st.st_mode & 077) return fail(error, relPath + " must not be accessible to group or others (mode 0700)");
    return true;
}
}
