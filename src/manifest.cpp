// SPDX-License-Identifier: GPL-3.0-or-later
#include "manifest.h"
#include "core.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QFile>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using Manifest::Entry;
using SafeFs::Fd;
constexpr char kFormat[] = "darling-prefix-manifest";
constexpr int kVersion = 1;
constexpr int kMaxDepth = 256; // one descriptor is held per level
constexpr qint64 kMaxLine = 1 << 20;
const char *const kClasses[] = {"", "app", "library", "runtime", "other"};

QString sysError(const char *what) { return QString(what) + ": " + QString::fromLocal8Bit(strerror(errno)); }
qint64 nanos(const timespec &t) { return qint64(t.tv_sec) * 1000000000 + t.tv_nsec; }
bool unchanged(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size && a.st_mode == b.st_mode
        && nanos(a.st_mtim) == nanos(b.st_mtim) && nanos(a.st_ctim) == nanos(b.st_ctim);
}
// Component-wise byte order ('/' sorts before every byte), which is the order the walk produces.
bool before(const QByteArray &a, const QByteArray &b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return (x == '/' ? 0 : uchar(x)) < (y == '/' ? 0 : uchar(y));
    });
}
bool confined(const QByteArray &path) {
    if (path.contains('\0')) return false;
    for (const QByteArray &part : path.split('/'))
        if (part.isEmpty() || part == "." || part == "..") return false;
    return true;
}

// The user.overlay.* attributes of an open file or directory. false: they could not be read.
bool overlayOf(int fd, QMap<QByteArray, QByteArray> *out) {
    const QByteArray prefix = "user.overlay.";
    const ssize_t size = ::flistxattr(fd, nullptr, 0);
    if (size <= 0) return size == 0 || errno == ENOTSUP;
    QByteArray names(size, Qt::Uninitialized);
    const ssize_t got = ::flistxattr(fd, names.data(), size_t(names.size()));
    if (got < 0) return false;
    for (const QByteArray &name : names.left(got).split('\0')) {
        if (!name.startsWith(prefix)) continue;
        const ssize_t length = ::fgetxattr(fd, name.constData(), nullptr, 0);
        if (length < 0) return false;
        QByteArray value(length, Qt::Uninitialized);
        if (::fgetxattr(fd, name.constData(), value.data(), size_t(length)) != length) return false;
        out->insert(name.mid(prefix.size()), value);
    }
    return true;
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
    bool hash(int fd, const QByteArray &path, const struct stat &start, QByteArray *hex, QString *reason) {
        struct stat end;
        QCryptographicHash digest(QCryptographicHash::Sha256);
        QByteArray buf(1 << 16, Qt::Uninitialized);
        qint64 total = 0;
        for (;;) {
            if (cancelled()) return false;
            const ssize_t n = ::read(fd, buf.data(), size_t(buf.size()));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { *reason = sysError("Cannot read"); return false; }
            if (n == 0) break;
            digest.addData(QByteArrayView(buf.constData(), n));
            total += n;
            if (opt.duringHash) opt.duringHash(path);
            if (total > start.st_size) break; // still growing: do not chase it
        }
        if (::fstat(fd, &end) != 0 || total != start.st_size || !unchanged(start, end)) {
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
        std::sort(names.begin(), names.end(), before);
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
        }
        const bool isDir = S_ISDIR(st.st_mode), isFile = S_ISREG(st.st_mode);
        Fd held(isDir || isFile ? ::openat(dir, name.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC
                                           | (isDir ? O_DIRECTORY : 0)) : -1);
        if (isDir || isFile) {
            struct stat opened;
            if (held.fd < 0 || ::fstat(held.fd, &opened) != 0) return problem(path, sysError("Cannot open"));
            // a directory's own changes are found after its subtree
            if (isDir ? opened.st_dev != st.st_dev || opened.st_ino != st.st_ino : !unchanged(st, opened))
                return problem(path, "Changed during the scan");
            if (!overlayOf(held.fd, &e.overlay)) return problem(path, sysError("Cannot read the attributes"));
        }
        if (isFile && (!opt.wantHash || opt.wantHash(e))) {
            QString reason;
            if (!hash(held.fd, path, st, &e.sha256, &reason)) {
                if (!reason.isEmpty()) problem(path, reason);
                return;
            }
        }
        if (!sink(e)) { stopped = true; return; }
        if (!isDir) return;
        if (depth >= kMaxDepth) return problem(path, "Too deeply nested");
        directory(held.fd, path + '/', depth + 1, st);
    }
};

QByteArray escaped(const QByteArray &bytes) { return bytes.toPercentEncoding("/ "); }
QByteArray encode(const Entry &e) {
    QJsonObject o{{"path", QString::fromLatin1(escaped(e.path))}, {"mode", qint64(e.mode)}, {"uid", qint64(e.uid)},
                  {"size", e.size}, {"mtime", e.mtimeNs}, {"ctime", e.ctimeNs}, {"inode", qint64(e.inode)}};
    if (e.rdev) o.insert("rdev", qint64(e.rdev));
    if (!e.sha256.isEmpty()) o.insert("sha256", QString::fromLatin1(e.sha256));
    if (e.type() == Manifest::Type::Link) o.insert("target", QString::fromLatin1(escaped(e.target)));
    if (e.cls != Manifest::Class::None) o.insert("class", kClasses[int(e.cls)]);
    if (!e.neededBy.isUndefined()) o.insert("needed_by", e.neededBy);
    QJsonObject overlay;
    for (auto it = e.overlay.cbegin(); it != e.overlay.cend(); ++it)
        overlay.insert(QString::fromLatin1(escaped(it.key())), QString::fromLatin1(escaped(it.value())));
    if (!overlay.isEmpty()) o.insert("overlay", overlay);
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}
// Only the exact spelling the writer produces is accepted.
bool unescaped(const QJsonValue &value, QByteArray *bytes) {
    const QByteArray text = value.toString().toUtf8();
    *bytes = QByteArray::fromPercentEncoding(text);
    return value.isString() && escaped(*bytes) == text;
}
// A field this version does not know must not be dropped silently. Empty when every key is known.
QString unknownField(const QJsonObject &o, const QStringList &known) {
    for (const QString &key : o.keys())
        if (!known.contains(key)) return "unknown field " + key;
    return {};
}
// Empty on success, else why the entry is refused.
QString decode(const QJsonObject &o, Entry *e) {
    const QString unknown = unknownField(o, {"path", "mode", "uid", "size", "mtime", "ctime", "inode", "rdev", "sha256",
                                             "target", "class", "needed_by", "overlay"});
    if (!unknown.isEmpty()) return unknown;
    for (const char *key : {"mode", "uid", "size", "mtime", "ctime", "inode"})
        if (!o.value(key).isDouble()) return QString("bad ") + key;
    if (!unescaped(o.value("path"), &e->path) || !confined(e->path)) return "bad path";
    e->mode = quint32(o.value("mode").toInteger()); e->uid = quint32(o.value("uid").toInteger());
    e->size = o.value("size").toInteger();
    e->mtimeNs = o.value("mtime").toInteger(); e->ctimeNs = o.value("ctime").toInteger();
    e->inode = quint64(o.value("inode").toInteger()); e->rdev = quint64(o.value("rdev").toInteger());
    if (o.contains("rdev") && o.value("rdev").toInteger() <= 0) return "bad rdev"; // read as 0 it would be a whiteout
    e->sha256 = o.value("sha256").toString().toLatin1();
    if (!e->sha256.isEmpty() && e->sha256.size() != 64) return "bad sha256";
    const bool link = e->type() == Manifest::Type::Link;
    if (link != o.contains("target") || (link && !unescaped(o.value("target"), &e->target))) return "bad target";
    if (o.contains("class")) {
        const QString name = o.value("class").toString();
        int cls = 1;
        while (cls < 5 && name != kClasses[cls]) ++cls;
        if (cls == 5) return "bad class";
        e->cls = Manifest::Class(cls);
    }
    e->neededBy = o.value("needed_by");
    if (o.contains("overlay") && !o.value("overlay").isObject()) return "bad overlay";
    const QJsonObject overlay = o.value("overlay").toObject();
    for (auto it = overlay.begin(); it != overlay.end(); ++it) {
        QByteArray name, value;
        if (!unescaped(it.key(), &name) || !unescaped(it.value(), &value)) return "bad overlay";
        e->overlay.insert(name, value);
    }
    return {};
}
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

bool save(const QString &root, const QString &relPath, const std::function<bool(const Sink &)> &produce,
          QString *error, QByteArray *sha256) {
    QCryptographicHash body(QCryptographicHash::Sha256), whole(QCryptographicHash::Sha256);
    const auto content = [&](const SafeFs::Sink &write) {
        const auto put = [&](const QByteArray &line) { whole.addData(line); return write(line); };
        const auto line = [&](const QByteArray &text) { body.addData(text); return put(text); };
        if (!line(QJsonDocument(QJsonObject{{"format", kFormat}, {"version", kVersion}}).toJson(QJsonDocument::Compact) + '\n'))
            return false;
        qint64 count = 0;
        QByteArray last;
        QString refused;
        const Sink add = [&](const Entry &e) {
            const QByteArray text = encode(e);
            if (!confined(e.path) || (count && !before(last, e.path))) refused = "Manifest paths are not confined, unique and ordered";
            else if (text.size() > kMaxLine) refused = "Manifest entry is too long";
            if (!refused.isEmpty()) return false;
            last = e.path; ++count;
            return line(text);
        };
        const bool produced = produce(add);
        if (!refused.isEmpty()) return fail(error, refused);
        if (!produced) return false;
        return put(QJsonDocument(QJsonObject{{"entries", count}, {"sha256", QString::fromLatin1(body.result().toHex())}})
                       .toJson(QJsonDocument::Compact) + '\n');
    };
    if (!SafeFs::writeStream(root, relPath, 0600, 0700, true, content, error)) return false;
    if (sha256) *sha256 = whole.result().toHex();
    return true;
}

bool load(const QString &root, const QString &relPath, const Sink &sink, QString *error, QByteArray *sha256) {
    qint64 size = 0;
    Fd fd(SafeFs::openRead(root, relPath, &size, error));
    if (fd.fd < 0) return false;
    QFile file;
    if (!file.open(fd.fd, QIODevice::ReadOnly)) return fail(error, "Cannot read the manifest");
    QCryptographicHash body(QCryptographicHash::Sha256), whole(QCryptographicHash::Sha256);
    qint64 count = 0;
    QByteArray last;
    for (bool header = true;; header = false) {
        const QByteArray line = file.readLine(kMaxLine + 2);
        if (!line.endsWith('\n')) return fail(error, "Manifest is truncated or damaged");
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        const QJsonObject o = doc.object();
        if (!doc.isObject()) return fail(error, "Manifest is damaged");
        whole.addData(line);
        if (header) {
            if (o.value("format").toString() != kFormat) return fail(error, "Not a manifest");
            if (o.value("version").toInteger() != kVersion) return fail(error, "Unknown manifest version");
            const QString unknown = unknownField(o, {"format", "version"});
            if (!unknown.isEmpty()) return fail(error, "Manifest header has an " + unknown);
        } else if (o.contains("entries")) {
            const QString unknown = unknownField(o, {"entries", "sha256"});
            if (!unknown.isEmpty()) return fail(error, "Manifest trailer has an " + unknown);
            if (o.value("entries").toInteger() != count || o.value("sha256").toString().toLatin1() != body.result().toHex()
                || !file.atEnd())
                return fail(error, "Manifest is damaged");
            break;
        } else {
            Entry e;
            const QString refused = decode(o, &e);
            if (!refused.isEmpty()) return fail(error, "Manifest has an invalid entry: " + refused);
            if (count && !before(last, e.path)) return fail(error, "Manifest has a duplicate or misordered path");
            last = e.path; ++count;
            if (!sink(e)) return fail(error, "Manifest reading stopped by its receiver");
        }
        body.addData(line);
    }
    if (sha256) *sha256 = whole.result().toHex();
    return true;
}

QByteArray shipped(const Entry &e) {
    Entry kept = e;
    kept.uid = 0;
    kept.size = kept.mtimeNs = kept.ctimeNs = 0;
    kept.inode = 0;
    return encode(kept);
}

QString changes(const QString &tree, const QString &root, const QString &relPath, const QByteArray &sha256, int *rehashed,
                const std::atomic<bool> *cancel) {
    QHash<QByteArray, Entry> saved;
    QCryptographicHash digest(QCryptographicHash::Sha256);
    QString error;
    if (!load(root, relPath, [&](const Entry &e) { saved.insert(e.path, e); digest.addData(shipped(e)); return true; }, &error))
        return "the manifest " + relPath + " cannot be read: " + error;
    if (digest.result().toHex() != sha256) return "the manifest " + relPath + " does not describe what was installed";
    const auto named = [](const QByteArray &path) { return QString::fromLatin1(path.left(300).toPercentEncoding("/ +")); };
    QString difference;
    int hashed = 0;
    ScanOptions options;
    options.cancel = cancel;
    options.wantHash = [&](const Entry &e) {
        const auto was = saved.constFind(e.path);
        const bool touched = was != saved.cend()
            && (was->size != e.size || was->mtimeNs != e.mtimeNs || was->ctimeNs != e.ctimeNs || was->inode != e.inode);
        hashed += touched;
        return touched;
    };
    const auto compare = [&](const Entry &e) {
        const auto was = saved.constFind(e.path);
        if (was == saved.cend()) difference = named(e.path) + " was added";
        else if (e.mode != was->mode || e.target != was->target || e.overlay != was->overlay
                 || (!e.sha256.isEmpty() && e.sha256 != was->sha256))
            difference = named(e.path) + " was changed";
        else saved.erase(was);
        return difference.isEmpty();
    };
    QVector<Problem> problems;
    const bool complete = scan(tree, options, compare, &problems, &error);
    if (rehashed) *rehashed = hashed;
    if (!difference.isEmpty()) return difference;
    if (!complete) return "the files cannot be checked: " + error;
    if (saved.isEmpty()) return {};
    const QList<QByteArray> gone = saved.keys();
    return named(*std::min_element(gone.begin(), gone.end(), before)) + " was removed";
}
}
