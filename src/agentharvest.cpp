// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "core.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QTemporaryDir>
#include <cerrno>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using SafeFs::Fd;

// Git with nothing inherited: no GIT_* variables, no system or user config, no hooks, fsmonitor, attributes or replace refs.
bool git(const QStringList &args, QByteArray *out, QString *error, const QByteArray &input = {}, int alsoOk = 0) {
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
    if (!process.waitForFinished(300000) || process.exitStatus() != QProcess::NormalExit || (process.exitCode() != 0 && process.exitCode() != alsoOk)) {
        // Only the subcommand: arguments and git's messages hold absolute paths, and errors reach logs.
        int at = 0;
        while (at < args.size() && args[at].startsWith('-')) at += args[at] == "-C" ? 2 : 1;
        return fail(error, "git " + args.value(at) + " failed (exit " + QString::number(process.exitCode()) + ")");
    }
    if (out) *out = process.readAllStandardOutput();
    return true;
}

bool validSha(const QString &sha) { return QRegularExpression("\\A[0-9a-f]{40}\\z").match(sha).hasMatch(); }

struct Entry {
    QByteArray mode, oid;
    qint64 size = 0;
    bool operator==(const Entry &other) const { return mode == other.mode && oid == other.oid; }
};
using Tree = QMap<QByteArray, Entry>;

bool listTree(const QString &gitDir, const QString &treeish, Tree *tree, QString *error) {
    QByteArray listing;
    if (!git({gitDir, "ls-tree", "-r", "-l", "-z", "--full-tree", treeish}, &listing, error)) return false;
    for (const QByteArray &line : listing.split('\0')) {
        const int tab = line.indexOf('\t');
        if (tab < 0) continue;
        const QList<QByteArray> fields = line.left(tab).simplified().split(' ');
        tree->insert(line.mid(tab + 1), {fields.value(0), fields.value(2), fields.value(3).toLongLong()});
    }
    return true;
}

// Characters that hide or reorder what a name looks like: controls, format (bidirectional, joiners, tags) and line breaks.
bool hidden(char32_t c) {
    const QChar::Category category = QChar::category(c);
    return category == QChar::Other_Control || category == QChar::Other_Format || category == QChar::Separator_Line
        || category == QChar::Separator_Paragraph || (c >= 0xE0000 && c <= 0xE007F);
}
// Paths are kept as bytes; refusals quote them with such characters escaped.
QString shown(const QByteArray &path) {
    QString text;
    for (const uint c : QString::fromUtf8(path).toUcs4())
        text += hidden(c) ? QString("\\u%1").arg(c, 4, 16, QChar('0')) : QString::fromUcs4(reinterpret_cast<const char32_t *>(&c), 1);
    return text;
}
bool cleanName(const QByteArray &name) {
    const QString text = QString::fromUtf8(name);
    if (text.toUtf8() != name) return false;
    for (const uint c : text.toUcs4())
        if (hidden(c)) return false;
    return true;
}
bool gitControlFile(const QByteArray &path) {
    const QByteArray name = path.mid(path.lastIndexOf('/') + 1).toLower();
    return name == ".gitattributes" || name == ".gitmodules";
}

// Marks a private folder as one the launcher made: its name alone could be the user's own.
const char Marker[] = ".darling-launcher-harvest";

// A launcher that died mid-harvest leaves its folder; a day is far longer than a harvest takes.
void sweep(const QString &beside) {
    const QRegularExpression name("\\Aharvest-[A-Za-z0-9]{6}\\z");
    for (const QFileInfo &old : QDir(beside).entryInfoList({"harvest-*"}, QDir::Dirs | QDir::NoSymLinks)) {
        struct stat dir {}, mark {};
        if (!name.match(old.fileName()).hasMatch() || ::lstat(QFile::encodeName(old.filePath()).constData(), &dir) != 0 || dir.st_uid != ::geteuid()
            || ::lstat(QFile::encodeName(old.filePath() + '/' + Marker).constData(), &mark) != 0 || !S_ISREG(mark.st_mode) || mark.st_uid != ::geteuid())
            continue;
        if (::time(nullptr) - dir.st_mtime > 24 * 3600) QDir(old.filePath()).removeRecursively();
    }
}

// New paths that differ from another path only by case, in any component: macOS could not hold both.
QStringList caseCollisions(const Tree &tree, const Tree &base) {
    const auto prefixes = [](const QByteArray &path) {
        QStringList result;
        const QString text = QString::fromUtf8(path);
        for (int at = text.indexOf('/'); at >= 0; at = text.indexOf('/', at + 1)) result << text.left(at);
        return result << text;
    };
    QHash<QString, QSet<QString>> spellings;
    for (auto it = tree.cbegin(); it != tree.cend(); ++it)
        for (const QString &prefix : prefixes(it.key())) spellings[prefix.toCaseFolded()].insert(prefix);
    QStringList result;
    for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
        if (base.contains(it.key())) continue;
        for (const QString &prefix : prefixes(it.key()))
            if (spellings.value(prefix.toCaseFolded()).size() > 1) { result << QString::fromUtf8(it.key()); break; }
    }
    return result;
}

// Walks the agent's tree through held descriptors and records every difference from the base tree.
struct Harvest {
    const AgentHarvest::Limits &limits;
    const Tree &base;
    QString workspace, gitDir;
    QSet<QByteArray> seen;                        // files, links and submodule folders; other folders do not count
    QList<QByteArray> untracked;
    Tree added;
    QStringList execChanged, excluded;
    qint64 changedBytes = 0;
    int entries = 0;
    QString error;

    bool refuse(const QString &what, const QByteArray &path) { return fail(&error, what + ": " + shown(path)); }
    bool cancelled() { return limits.cancelled && limits.cancelled() && !fail(&error, "Cancelled"); }

    static QByteArray blobId(const QByteArray &data) {
        QCryptographicHash hash(QCryptographicHash::Sha1);
        hash.addData("blob " + QByteArray::number(data.size()) + '\0');
        hash.addData(data);
        return hash.result().toHex();
    }
    bool oldIsBinary(const Entry &old, bool *binary) {
        QByteArray data;
        if (!git({gitDir, "cat-file", "blob", QString::fromLatin1(old.oid)}, &data, &error)) return false;
        *binary = data.contains('\0');
        return true;
    }
    static QByteArray modeOf(const struct stat &st) { return st.st_mode & S_IXUSR ? "100755" : "100644"; }
    bool count(qint64 bytes, const QByteArray &path) {
        changedBytes += bytes;
        return changedBytes <= limits.maxChangedBytes
            || refuse("Too much changed content (a changed file counts whole against the " + QString::number(limits.maxChangedBytes) + " byte patch limit)", path);
    }
    bool store(const QByteArray &data, const Entry &entry, const QByteArray &path) {
        QByteArray written;
        if (!git({gitDir, "hash-object", "-w", "--no-filters", "--stdin"}, &written, &error, data)) return false;
        if (written.trimmed() != entry.oid) return refuse("Object id mismatch", path);
        added.insert(path, entry);
        return true;
    }

    // A file the base tree has. Another size already means changed, so only changed content needs the cap.
    bool tracked(int dirFd, const char *name, const QByteArray &path, const Entry &old) {
        if (limits.beforeOpen) limits.beforeOpen(path);
        Fd fd(::openat(dirFd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st {};
        if (fd.fd < 0 || ::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode)) return refuse("Cannot read a regular file", path);
        if (old.mode == "120000") return refuse("Change to a tracked symlink", path);
        if (st.st_size > limits.maxFileBytes) return refuse("File is too large", path);
        if (st.st_size != old.size && !count(st.st_size, path)) return false;
        QByteArray data(st.st_size, Qt::Uninitialized);
        if (!SafeFs::preadFull(fd.fd, data.data(), data.size(), 0)) return refuse("File changed while it was read", path);
        const Entry now{modeOf(st), blobId(data), st.st_size};
        if (now == old) return true;
        // A hard link may point at any file of this user, inside the workspace or not.
        if (st.st_nlink != 1) return refuse("Changed file has more than one hard link", path);
        if (now.mode != old.mode) execChanged << QString::fromUtf8(path);
        if (now.oid == old.oid) { added.insert(path, now); return true; }
        if (st.st_size == old.size && !count(st.st_size, path)) return false;
        bool binary = false;
        if (!oldIsBinary(old, &binary)) return false;
        if (binary || data.contains('\0')) return refuse("Binary change to a tracked file", path);
        return store(data, now, path);
    }

    // A file the base tree does not have: binary ones are left out, so reading stops at the first NUL.
    bool newFile(const QByteArray &path) {
        if (limits.beforeOpen) limits.beforeOpen(path);
        qint64 size = 0;
        Fd fd(SafeFs::openRead(workspace, "source/" + QString::fromUtf8(path), &size, nullptr));
        struct stat st {};
        if (fd.fd < 0 || ::fstat(fd.fd, &st) != 0) return refuse("Cannot read a regular file", path);
        if (st.st_nlink != 1) return refuse("New file has more than one hard link", path);
        const qint64 room = qMin(limits.maxFileBytes, limits.maxChangedBytes - changedBytes);
        QByteArray data;
        while (data.size() < size && data.size() <= room) {
            QByteArray chunk(qMin<qint64>(size - data.size(), 64 * 1024), Qt::Uninitialized);
            if (!SafeFs::preadFull(fd.fd, chunk.data(), chunk.size(), data.size())) return refuse("File changed while it was read", path);
            if (chunk.contains('\0')) { excluded << QString::fromUtf8(path); return true; }
            data += chunk;
        }
        if (size > limits.maxFileBytes) return refuse("File is too large", path);
        if (!count(size, path)) return false;
        const Entry now{modeOf(st), blobId(data), size};
        if (now.mode == "100755") execChanged << QString::fromUtf8(path);
        return store(data, now, path);
    }

    // Leaves out what the base commit's .gitignore files name. Their copies are the only files in `rules`.
    bool addUntracked(const QString &rules) {
        QDir().mkpath(rules);
        for (auto it = base.cbegin(); it != base.cend(); ++it) {
            if ((it.key() != ".gitignore" && !it.key().endsWith("/.gitignore")) || !it->mode.startsWith("100")) continue;
            QByteArray data;
            if (!git({gitDir, "cat-file", "blob", QString::fromLatin1(it->oid)}, &data, &error)
                || !SafeFs::writeFile(rules, QString::fromUtf8(it.key()), data, 0600, 0700, false, &error)) return false;
        }
        QByteArray input, output;
        for (const QByteArray &path : std::as_const(untracked)) input += "./" + path + '\0';
        if (!untracked.isEmpty()
            && !git({"-C", rules, gitDir, "--work-tree=.", "-c", "core.excludesFile=/dev/null", "check-ignore", "--no-index", "-z", "--stdin"},
                    &output, &error, input, 1)) return false; // 1: nothing is ignored
        const QList<QByteArray> matched = output.split('\0');
        const QSet<QByteArray> ignored(matched.begin(), matched.end());
        for (const QByteArray &path : std::as_const(untracked)) {
            if (cancelled()) return false;
            if (ignored.contains("./" + path)) excluded << QString::fromUtf8(path);
            else if (!newFile(path)) return false;
        }
        return true;
    }

    bool link(int dirFd, const char *name, const QByteArray &path) {
        QByteArray target(4096, Qt::Uninitialized);
        const ssize_t len = ::readlinkat(dirFd, name, target.data(), size_t(target.size()));
        if (limits.beforeOpen) limits.beforeOpen(path);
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
            if (cancelled()) return false;
            if (++entries > limits.maxEntries) return refuse("Too many files", path);
            if (!cleanName(name)) return refuse("Name with control characters or invalid UTF-8", path);
            if (name.toLower() == ".git") return refuse(".git change", path);
            struct stat st {};
            if (::fstatat(dirfd(dir), item->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) return refuse("Cannot inspect", path);
            const bool gitlinkPath = base.value(path).mode == "160000";
            if (!S_ISDIR(st.st_mode) || gitlinkPath) seen.insert(path);
            if (gitlinkPath && !S_ISDIR(st.st_mode)) return refuse("Gitlink (submodule) change", path);
            if (S_ISDIR(st.st_mode)) {
                if (depth >= limits.maxDepth) return refuse("Folders are nested too deeply", path);
                if (limits.beforeOpen) limits.beforeOpen(path);
                const int child = ::openat(dirfd(dir), item->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (child < 0) return refuse("Cannot open folder", path);
                if (!directory(child, path + '/', depth + 1)) return false;
            } else if (S_ISLNK(st.st_mode)) {
                if (!link(dirfd(dir), item->d_name, path)) return false;
            } else if (S_ISREG(st.st_mode)) {
                const auto old = base.constFind(path);
                if (old == base.cend()) untracked << path;
                else if (!tracked(dirfd(dir), item->d_name, path, *old)) return false;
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
    bool done = false;
    const auto cleanup = qScopeGuard([&] { if (!done) QDir(source).removeRecursively(); });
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
    done = git({"-C", source, "checkout", "-q", "agent"}, nullptr, error);
    return done;
}

Result patch(const QString &cleanClone, const QString &baseSha, const QString &workspace, const Limits &limits) {
    Result result;
    const auto failed = [](const QString &why) { Result r; r.error = why; return r; };
    if (!validSha(baseSha)) return failed("The base commit must be a full object id");
    const QString beside = QFileInfo(cleanClone).absolutePath();
    sweep(beside);
    // Beside the clean clone: launcher-owned, unlike /tmp which agent sandboxes can usually write.
    QTemporaryDir temp(beside + "/harvest-XXXXXX");
    QFile marker(temp.path() + '/' + Marker);
    if (!temp.isValid() || !marker.open(QIODevice::WriteOnly)) return failed("Cannot create a private folder beside the clean clone");
    marker.close();
    const QString store = temp.path() + "/store", gitDir = "--git-dir=" + store;
    QByteArray objects;
    QString error;
    if (!git({"-C", cleanClone, "rev-parse", "--path-format=absolute", "--git-path", "objects"}, &objects, &error)
        || !git({"init", "-q", "--bare", "--template=", store}, nullptr, &error))
        return failed(error);
    QDir().mkpath(store + "/objects/info");
    QFile alternates(store + "/objects/info/alternates");
    if (!alternates.open(QIODevice::WriteOnly) || alternates.write(objects) != objects.size()) return failed("Cannot set up the private repository");
    alternates.close();
    Tree base;
    if (!listTree(gitDir, baseSha, &base, &error)) return failed(error);

    const Fd root(::open(QFile::encodeName(workspace).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const int source = root.fd < 0 ? -1 : ::openat(root.fd, "source", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (source < 0) return failed("The workspace has no source folder (or it is a link)");
    Harvest harvest{limits, base, workspace, gitDir};
    if (!harvest.directory(source, {}, 0) || !harvest.addUntracked(temp.path() + "/rules")) return failed(harvest.error);

    // Removals go first so a file can become a folder and back.
    QByteArray index;
    QList<QByteArray> changed;
    Tree expected = base;
    qint64 removedBytes = 0;
    for (auto it = base.cbegin(); it != base.cend(); ++it) {
        if (harvest.seen.contains(it.key())) continue;
        if (harvest.cancelled()) return failed(harvest.error);
        if (it->mode == "160000") return failed("Gitlink (submodule) change: " + shown(it.key()));
        if (it->mode == "120000") return failed("Removal of a tracked symlink: " + shown(it.key()));
        // A removed file's content is all in the patch.
        if ((removedBytes += it->size) > limits.maxChangedBytes) return failed("The patch is too large");
        bool binary = false;
        if (!harvest.oldIsBinary(*it, &binary)) return failed(harvest.error);
        if (binary) return failed("Binary change (removal) of a tracked file: " + shown(it.key()));
        index += "0 " + QByteArray(40, '0') + '\t' + it.key() + '\0';
        expected.remove(it.key());
        changed << it.key();
    }
    for (auto it = harvest.added.cbegin(); it != harvest.added.cend(); ++it) {
        index += it->mode + ' ' + it->oid + '\t' + it.key() + '\0';
        expected.insert(it.key(), *it);
        changed << it.key();
    }
    QByteArray tree;
    Tree written;
    if (!git({gitDir, "read-tree", baseSha}, nullptr, &error)
        || !git({gitDir, "update-index", "-z", "--index-info"}, nullptr, &error, index)
        || !git({gitDir, "write-tree"}, &tree, &error))
        return failed(error);
    result.tree = QString::fromLatin1(tree.trimmed());
    if (!listTree(gitDir, result.tree, &written, &error)) return failed(error);
    // update-index skips names it rejects (git~1, ".git.") and still succeeds.
    for (const Tree *side : {&expected, &written})
        for (auto it = side->cbegin(); it != side->cend(); ++it)
            if (!expected.contains(it.key()) || !written.contains(it.key()) || !(expected.value(it.key()) == written.value(it.key())))
                return failed("git did not keep this path as it is: " + shown(it.key()));
    for (const QByteArray &path : std::as_const(changed)) {
        if (gitControlFile(path)) return failed("Change to git's own control file: " + shown(path));
        const QString name = QString::fromUtf8(path);
        result.changed << name;
        if (path.toLower().startsWith(".github/") || path == ".gitignore" || path.endsWith("/.gitignore") || harvest.execChanged.contains(name))
            result.sensitive << name;
    }
    for (const QString &name : caseCollisions(expected, base))
        if (!result.sensitive.contains(name)) result.sensitive << name;
    if (!git({gitDir, "diff-tree", "-r", "-p", "-M", "--no-ext-diff", "--no-textconv", "--full-index", "--no-color", "--src-prefix=a/", "--dst-prefix=b/",
              baseSha, result.tree}, &result.patch, &error))
        return failed(error);
    if (result.patch.size() > limits.maxChangedBytes) return failed("The patch is too large");
    result.execChanged = harvest.execChanged;
    result.excluded = harvest.excluded;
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
