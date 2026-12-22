// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "core.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using SafeFs::Fd;

// Git with nothing inherited: no GIT_* variables, no system or user config, no hooks, fsmonitor, attributes or replace refs.
bool git(const QStringList &args, QByteArray *out, QString *error, const QByteArray &input = {}) {
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : env.keys())
        if (key.startsWith("GIT_")) env.remove(key);
    for (const auto &[key, value] : {std::pair{"GIT_CONFIG_NOSYSTEM", "1"}, std::pair{"GIT_CONFIG_GLOBAL", "/dev/null"},
                                     std::pair{"GIT_ATTR_NOSYSTEM", "1"}, std::pair{"GIT_NO_REPLACE_OBJECTS", "1"}, std::pair{"GIT_TERMINAL_PROMPT", "0"}})
        env.insert(key, value);
    QProcess process;
    process.setProcessEnvironment(env);
    process.start("git", QStringList{"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "-c", "core.attributesFile=/dev/null",
                                     "-c", "core.autocrlf=false"} + args);
    process.write(input);
    process.closeWriteChannel();
    if (!process.waitForFinished(300000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return fail(error, "git " + args.join(' ') + " failed: " + QString::fromUtf8(process.readAllStandardError()).trimmed());
    if (out) *out = process.readAllStandardOutput();
    return true;
}

bool validSha(const QString &sha) { return QRegularExpression("\\A([0-9a-f]{40}|[0-9a-f]{64})\\z").match(sha).hasMatch(); }

struct Entry {
    QByteArray mode, oid;
};

// Paths are kept as bytes; refusals quote them with unprintable characters escaped.
QString shown(const QByteArray &path) {
    QString text;
    for (const QChar c : QString::fromUtf8(path))
        text += c.isPrint() ? QString(c) : QString("\\u%1").arg(c.unicode(), 4, 16, QChar('0'));
    return text;
}
bool cleanName(const QByteArray &name) {
    const QString text = QString::fromUtf8(name);
    if (text.toUtf8() != name) return false;
    for (const QChar c : text)
        if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format) return false;
    return true;
}
bool gitControlFile(const QByteArray &path) {
    const QByteArray name = path.mid(path.lastIndexOf('/') + 1).toLower();
    return name == ".gitattributes" || name == ".gitmodules";
}

// Walks the agent's tree through held descriptors and records every difference from the base tree.
struct Harvest {
    const AgentHarvest::Limits &limits;
    const QMap<QByteArray, Entry> &base;
    QString store; // the private repository
    QSet<QByteArray> seen;
    QByteArray additions;
    QStringList execChanged;
    int entries = 0;
    QString error;

    bool refuse(const QString &what, const QByteArray &path) { return fail(&error, what + ": " + shown(path)); }

    QByteArray blobId(const QByteArray &data) const {
        QCryptographicHash hash(base.isEmpty() || base.first().oid.size() == 40 ? QCryptographicHash::Sha1 : QCryptographicHash::Sha256);
        hash.addData("blob " + QByteArray::number(data.size()) + '\0');
        hash.addData(data);
        return hash.result().toHex();
    }

    bool file(int dirFd, const char *name, const QByteArray &path) {
        Fd fd(::openat(dirFd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st {};
        if (fd.fd < 0 || ::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode)) return refuse("Cannot read a regular file", path);
        if (st.st_size > limits.maxFileBytes) return refuse("File is too large", path);
        QByteArray data(st.st_size, Qt::Uninitialized);
        if (!SafeFs::preadFull(fd.fd, data.data(), data.size(), 0)) return refuse("File changed while it was read", path);
        const QByteArray mode = st.st_mode & S_IXUSR ? "100755" : "100644", oid = blobId(data);
        const Entry old = base.value(path);
        if (old.oid == oid && old.mode == mode) return true;
        // A hard link may point at any file of this user, inside the workspace or not.
        if (st.st_nlink != 1) return refuse("Changed file has more than one hard link", path);
        if (old.mode != mode && (mode == "100755" || old.mode == "100755")) execChanged << QString::fromUtf8(path);
        if (old.oid != oid) {
            QByteArray written;
            if (!git({"--git-dir=" + store, "hash-object", "-w", "--no-filters", "--stdin"}, &written, &error, data)) return false;
            if (written.trimmed() != oid) return refuse("Object id mismatch", path);
        }
        additions += mode + ' ' + oid + '\t' + path + '\0';
        return true;
    }

    bool link(int dirFd, const char *name, const QByteArray &path) {
        QByteArray target(4096, Qt::Uninitialized);
        const ssize_t len = ::readlinkat(dirFd, name, target.data(), size_t(target.size()));
        const Entry old = base.value(path);
        if (len < 0 || len >= target.size() || old.mode != "120000" || old.oid != blobId(target.left(len)))
            return refuse("New or changed symlink", path);
        return true;
    }

    bool directory(int fd, const QByteArray &prefix, int depth) {
        DIR *dir = ::fdopendir(fd);
        if (!dir) { ::close(fd); return refuse("Cannot list folder", prefix); }
        const std::unique_ptr<DIR, int (*)(DIR *)> closer(dir, ::closedir);
        const bool gitlink = base.value(prefix.chopped(prefix.isEmpty() ? 0 : 1)).mode == "160000";
        for (;;) {
            errno = 0;
            const dirent *item = ::readdir(dir);
            if (!item) return errno == 0 || refuse("Cannot list folder", prefix);
            const QByteArray name = item->d_name, path = prefix + name;
            if (name == "." || name == ".." || (prefix.isEmpty() && name == ".git")) continue;
            if (gitlink) return refuse("Gitlink (submodule) change", path);
            if (++entries > limits.maxEntries) return refuse("Too many files", path);
            if (!cleanName(name)) return refuse("Name with control characters or invalid UTF-8", path);
            if (name.toLower() == ".git") return refuse(".git change", path);
            struct stat st {};
            if (::fstatat(dirfd(dir), item->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) return refuse("Cannot inspect", path);
            seen.insert(path);
            if (base.value(path).mode == "160000" && !S_ISDIR(st.st_mode)) return refuse("Gitlink (submodule) change", path);
            if (S_ISDIR(st.st_mode)) {
                if (depth >= limits.maxDepth) return refuse("Folders are nested too deeply", path);
                const int child = ::openat(dirfd(dir), item->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (child < 0) return refuse("Cannot open folder", path);
                if (!directory(child, path + '/', depth + 1)) return false;
            } else if (S_ISLNK(st.st_mode)) {
                if (!link(dirfd(dir), item->d_name, path)) return false;
            } else if (S_ISREG(st.st_mode)) {
                if (!file(dirfd(dir), item->d_name, path)) return false;
            } else {
                return refuse("Special file", path);
            }
        }
    }
};
}

namespace AgentHarvest {
QString sourceDir(const QString &workspace) { return workspace + "/source"; }

bool prepare(const QString &cleanClone, const QString &baseSha, const QString &workspace, QString *error) {
    if (!validSha(baseSha)) return fail(error, "The base commit must be a full object id");
    const QString source = sourceDir(workspace);
    if (::mkdir(QFile::encodeName(source).constData(), 0700) != 0) return fail(error, "Cannot create a new source folder in the workspace");
    // A fetch over the pack protocol shares no files with the clean clone and brings no remotes, hooks or config.
    if (!git({"init", "-q", "--template=", source}, nullptr, error)
        || !git({"-C", source, "fetch", "-q", "--no-tags", "--no-write-fetch-head", "file://" + QFileInfo(cleanClone).absoluteFilePath(), baseSha + ":refs/heads/agent"}, nullptr, error))
        return false;
    // Keeps the checkout byte-identical to the blobs whatever the tree's .gitattributes asks for.
    QDir().mkpath(source + "/.git/info");
    QFile attributes(source + "/.git/info/attributes");
    if (!attributes.open(QIODevice::WriteOnly) || attributes.write("* -text -filter -ident !eol !working-tree-encoding\n") < 0)
        return fail(error, "Cannot write the source attributes");
    attributes.close();
    return git({"-C", source, "checkout", "-q", "agent"}, nullptr, error);
}

Result patch(const QString &cleanClone, const QString &baseSha, const QString &workspace, const Limits &limits) {
    Result result;
    const auto failed = [&](const QString &why) { return Result{{}, {}, {}, why}; };
    if (!validSha(baseSha)) return failed("The base commit must be a full object id");
    // Beside the clean clone: launcher-owned, unlike /tmp which agent sandboxes can usually write.
    QTemporaryDir temp(QFileInfo(cleanClone).absolutePath() + "/harvest-XXXXXX");
    if (!temp.isValid()) return failed("Cannot create a private folder beside the clean clone");
    const QString store = temp.path() + "/store", gitDir = "--git-dir=" + store;
    QByteArray objects, listing;
    QString error;
    if (!git({"-C", cleanClone, "rev-parse", "--path-format=absolute", "--git-path", "objects"}, &objects, &error)
        || !git({"init", "-q", "--bare", "--template=", store}, nullptr, &error))
        return failed(error);
    QDir().mkpath(store + "/objects/info");
    QFile alternates(store + "/objects/info/alternates");
    if (!alternates.open(QIODevice::WriteOnly) || alternates.write(objects) != objects.size()) return failed("Cannot set up the private repository");
    alternates.close();
    if (!git({gitDir, "ls-tree", "-r", "-z", "--full-tree", baseSha}, &listing, &error)) return failed(error);
    QMap<QByteArray, Entry> base;
    for (const QByteArray &line : listing.split('\0')) {
        const int tab = line.indexOf('\t');
        if (tab < 0) continue;
        const QList<QByteArray> fields = line.left(tab).split(' ');
        base.insert(line.mid(tab + 1), {fields.value(0), fields.value(2)});
    }

    const Fd root(::open(QFile::encodeName(workspace).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const int source = root.fd < 0 ? -1 : ::openat(root.fd, "source", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (source < 0) return failed("The workspace has no source folder (or it is a link)");
    Harvest harvest{limits, base, store};
    if (!harvest.directory(source, {}, 0)) return failed(harvest.error);

    // Removals go first so a file can become a folder and back.
    QByteArray index;
    for (auto it = base.cbegin(); it != base.cend(); ++it) {
        if (harvest.seen.contains(it.key())) continue;
        if (it->mode == "160000") return failed("Gitlink (submodule) change: " + shown(it.key()));
        index += "0 " + QByteArray(it->oid.size(), '0') + '\t' + it.key() + '\0';
    }
    index += harvest.additions;
    QByteArray tree, names;
    if (!git({gitDir, "read-tree", baseSha}, nullptr, &error)
        || !git({gitDir, "update-index", "-z", "--index-info"}, nullptr, &error, index)
        || !git({gitDir, "write-tree"}, &tree, &error))
        return failed(error);
    const QStringList diff{gitDir, "diff-tree", "-r", "--no-ext-diff", "--no-textconv"};
    const QStringList trees{baseSha, QString::fromLatin1(tree.trimmed())};
    if (!git(diff + QStringList{"-z", "--numstat", "--no-renames"} + trees, &names, &error)) return failed(error);
    for (const QByteArray &record : names.split('\0')) {
        if (record.isEmpty()) continue;
        const QByteArray path = record.mid(record.indexOf('\t', record.indexOf('\t') + 1) + 1);
        if (gitControlFile(path)) return failed("Change to git's own control file: " + shown(path));
        if (record.startsWith("-\t")) return failed("Binary change: " + shown(path));
        result.changed << QString::fromUtf8(path);
    }
    if (!git(diff + QStringList{"-p", "-M", "--full-index", "--no-color", "--src-prefix=a/", "--dst-prefix=b/"} + trees, &result.patch, &error))
        return failed(error);
    result.execChanged = harvest.execChanged;
    return result;
}

bool readWorkspaceFile(const QString &workspace, const QString &name, qint64 maxBytes, QByteArray *data, bool *exists, QString *error) {
    data->clear(); *exists = false;
    struct stat st {};
    if (::lstat(QFile::encodeName(workspace + '/' + name).constData(), &st) != 0 && errno == ENOENT) return true;
    qint64 size = 0;
    Fd file(SafeFs::openRead(workspace, name, &size, error));
    if (file.fd < 0) return false;
    if (::fstat(file.fd, &st) != 0 || st.st_nlink != 1) return fail(error, name + " has more than one hard link");
    if (size > maxBytes) return fail(error, name + " is too large");
    QByteArray bytes(size, Qt::Uninitialized);
    if (!SafeFs::preadFull(file.fd, bytes.data(), size, 0)) return fail(error, "Cannot read " + name);
    *data = bytes; *exists = true;
    return true;
}

bool appendWorkspaceFile(const QString &workspace, const QString &name, const QByteArray &data, qint64 maxBytes, QString *error) {
    qint64 size = 0;
    Fd file(SafeFs::openWrite(workspace, name, 0600, 0700, true, &size, error));
    if (file.fd < 0) return false;
    if (size + data.size() > maxBytes) return fail(error, name + " would exceed its size limit");
    if (::fcntl(file.fd, F_SETFL, O_APPEND) != 0 || ::write(file.fd, data.constData(), size_t(data.size())) != data.size())
        return fail(error, "Cannot append to " + name);
    return true;
}
}
