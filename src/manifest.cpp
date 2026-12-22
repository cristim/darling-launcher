// SPDX-License-Identifier: GPL-3.0-or-later
#include "manifest.h"
#include "core.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QFile>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using Manifest::Entry;
using SafeFs::Fd;
constexpr int kMaxDepth = 256; // one descriptor is held per level

QString sysError(const char *what) { return QString(what) + ": " + QString::fromLocal8Bit(strerror(errno)); }
qint64 nanos(const timespec &t) { return qint64(t.tv_sec) * 1000000000 + t.tv_nsec; }
bool unchanged(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size && a.st_mode == b.st_mode
        && nanos(a.st_mtim) == nanos(b.st_mtim) && nanos(a.st_ctim) == nanos(b.st_ctim);
}
struct Walk {
    const Manifest::ScanOptions &opt;
    const Manifest::Sink &sink;
    QVector<Manifest::Problem> *problems;
    quint64 mount = 0;
    bool stopped = false;

    bool cancelled() const { return opt.cancel && opt.cancel->load(); }
    bool halted() const { return stopped || cancelled(); }
    void problem(const QByteArray &path, const QString &reason) { problems->append({path, reason}); }
    // st_dev cannot tell a bind mount of the same filesystem apart; the mount id can. false: the kernel gives none
    bool mountOf(int dir, const char *name, const QByteArray &path, quint64 *id) const {
        struct statx sx {};
        const int flags = AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | (*name ? 0 : AT_EMPTY_PATH);
        if (::statx(dir, name, flags, STATX_MNT_ID, &sx) != 0) return false;
        if (opt.afterStatx) opt.afterStatx(path, sx);
        *id = sx.stx_mnt_id;
        return sx.stx_mask & STATX_MNT_ID;
    }
    // false: *reason says why the content is not to be trusted (empty when cancelled)
    bool hash(int dir, const char *name, const QByteArray &path, const struct stat &seen, QByteArray *hex, QString *reason) {
        Fd file(::openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat start, end;
        if (file.fd < 0 || ::fstat(file.fd, &start) != 0) { *reason = sysError("Cannot open"); return false; }
        if (!unchanged(seen, start)) { *reason = "Changed during the scan"; return false; }
        QCryptographicHash digest(QCryptographicHash::Sha256);
        QByteArray buf(1 << 16, Qt::Uninitialized);
        qint64 total = 0;
        for (;;) {
            if (cancelled()) return false;
            const ssize_t n = ::read(file.fd, buf.data(), size_t(buf.size()));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { *reason = sysError("Cannot read"); return false; }
            if (n == 0) break;
            digest.addData(QByteArrayView(buf.constData(), n));
            total += n;
            if (opt.duringHash) opt.duringHash(path);
            if (total > start.st_size) break; // still growing: do not chase it
        }
        if (::fstat(file.fd, &end) != 0 || total != start.st_size || !unchanged(start, end)) {
            *reason = "Changed while it was hashed";
            return false;
        }
        *hex = digest.result().toHex();
        return true;
    }
    // `seen` is the directory's stat from before it was listed
    void directory(int fd, const QByteArray &prefix, int depth, const struct stat &seen) {
        const QByteArray path = prefix.chopped(prefix.isEmpty() ? 0 : 1);
        QVector<QByteArray> names;
        {
            const int copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
            DIR *dir = copy < 0 ? nullptr : ::fdopendir(copy);
            if (!dir) { if (copy >= 0) ::close(copy); problem(path, sysError("Cannot list")); return; }
            errno = 0;
            while (const dirent *item = ::readdir(dir)) {
                if (strcmp(item->d_name, ".") && strcmp(item->d_name, "..")) names.append(item->d_name);
                errno = 0;
            }
            if (errno) problem(path, sysError("Cannot list"));
            ::closedir(dir);
        }
        std::sort(names.begin(), names.end());
        for (const QByteArray &name : names) {
            if (halted()) return;
            entry(fd, name, prefix + name, depth);
        }
        struct stat now;
        if (halted()) return;
        if (::fstat(fd, &now) != 0 || now.st_ino != seen.st_ino || nanos(now.st_mtim) != nanos(seen.st_mtim)
            || nanos(now.st_ctim) != nanos(seen.st_ctim))
            problem(path, "Changed during the scan");
    }
    void entry(int dir, const QByteArray &name, const QByteArray &path, int depth) {
        if (opt.skip && opt.skip(path)) return;
        struct stat st;
        if (::fstatat(dir, name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return problem(path, sysError("Cannot inspect"));
        quint64 id = 0;
        if (!mountOf(dir, name.constData(), path, &id)) return problem(path, "Cannot tell which mount it is on");
        if (id != mount) return problem(path, "On another mount, not scanned");
        Entry e;
        e.path = path; e.mode = st.st_mode; e.uid = st.st_uid; e.size = st.st_size;
        e.mtimeNs = nanos(st.st_mtim); e.ctimeNs = nanos(st.st_ctim);
        e.inode = st.st_ino; e.rdev = st.st_rdev;
        if (opt.beforeOpen) opt.beforeOpen(path);
        if (S_ISLNK(st.st_mode)) {
            QByteArray target(PATH_MAX, Qt::Uninitialized);
            const ssize_t n = ::readlinkat(dir, name.constData(), target.data(), size_t(target.size()));
            if (n < 0 || n >= target.size()) return problem(path, "Cannot read the link");
            e.target = target.left(n);
        } else if (S_ISREG(st.st_mode)) {
            if (!opt.wantHash || opt.wantHash(e)) {
                QString reason;
                if (!hash(dir, name.constData(), path, st, &e.sha256, &reason)) {
                    if (!reason.isEmpty()) problem(path, reason);
                    return;
                }
            } else if (::faccessat(dir, name.constData(), R_OK, AT_EACCESS) != 0) {
                return problem(path, sysError("Cannot read"));
            }
        }
        if (!sink(e)) { stopped = true; return; }
        if (!S_ISDIR(st.st_mode)) return;
        if (depth >= kMaxDepth) return problem(path, "Too deeply nested");
        Fd child(::openat(dir, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        struct stat opened;
        if (child.fd < 0 || ::fstat(child.fd, &opened) != 0) return problem(path, sysError("Cannot open"));
        if (opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) return problem(path, "Changed during the scan");
        directory(child.fd, path + '/', depth + 1, st);
    }
};

}

namespace Manifest {
bool scan(const QString &root, const ScanOptions &options, const Sink &sink, QVector<Problem> *problems, QString *error) {
    problems->clear();
    Fd dir(::open(QFile::encodeName(root).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat st;
    if (dir.fd < 0 || ::fstat(dir.fd, &st) != 0) return fail(error, sysError("Cannot open the directory to scan"));
    Walk walk{options, sink, problems};
    if (!walk.mountOf(dir.fd, "", {}, &walk.mount))
        return fail(error, "The kernel does not report mount ids, so the scan is refused");
    walk.directory(dir.fd, {}, 1, st);
    if (walk.cancelled()) return fail(error, "Cancelled");
    if (walk.stopped) return fail(error, "Scan stopped by its receiver");
    if (!problems->isEmpty())
        return fail(error, QString("%1 entries could not be scanned, first: %2: %3").arg(problems->size())
                               .arg(QString::fromUtf8(problems->first().path), problems->first().reason));
    return true;
}
}
