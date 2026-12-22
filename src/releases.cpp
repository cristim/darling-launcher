// SPDX-License-Identifier: GPL-3.0-or-later
#include "releases.h"
#include "safefs.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>
#include <sys/utsname.h>
#include <QDir>
#include <QJsonArray>
#include <QProcess>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QFile>
#include <QSet>
#include <QDirIterator>
#include <sys/stat.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <limits>
#include <optional>
#include <climits>
#include <unistd.h>
namespace LauncherReleases {
QProcessEnvironment tarEnvironment() {
    // Nothing is inherited: TAR_OPTIONS or XZ_OPT could change what is extracted after it was vetted.
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin:/bin");
    environment.insert("LC_ALL", "C");
    environment.insert("XZ_DEFAULTS", "--memlimit-decompress=256MiB");  // xz -9 needs 65 MiB
    return environment;
}
QString finish(QProcess &process, int timeout, const Cancelled &cancelled, QByteArray *output) {
    QElapsedTimer clock; clock.start();
    QByteArray bytes, errors;
    qint64 count = 0;
    QString reason;
    do {
        process.waitForFinished(100);
        const QByteArray chunk = process.readAllStandardOutput();
        const QByteArray diagnostics = process.readAllStandardError();
        count += chunk.size() + diagnostics.size();
        if (errors.size() < 4096) errors += diagnostics.left(4096 - errors.size());
        if (output) bytes += chunk;
        if (cancelled && cancelled()) reason = "Cancelled";
        else if (count > 64 * 1024 * 1024) reason = "process output limit exceeded";
        else if (clock.elapsed() > timeout) reason = "process timed out";
        else if (process.error() == QProcess::FailedToStart) reason = "process failed to start";
        if (!reason.isEmpty()) { process.kill(); process.waitForFinished(5000); return reason; }
    } while (process.state() != QProcess::NotRunning);
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        // First line only, so a failure like an old gh rejecting --source-ref is diagnosable without dumping logs.
        QString line = QString::fromUtf8(errors).split('\n', Qt::SkipEmptyParts).value(0).simplified();
        line.removeIf([](QChar c) { return c.unicode() < 0x20 || c.unicode() == 0x7f; });  // no terminal escapes into the UI
        line = line.left(200);
        return line.isEmpty() ? "process exited unsuccessfully" : "process exited unsuccessfully: " + line;
    }
    if (output) *output = bytes;
    return {};
}
bool validTag(const QString &tag) {
    static const QRegularExpression pattern(R"(\Av\d{4}\.\d\d\.\d\d-[0-9a-f]{7}(-r\d+)?\z)");
    return pattern.match(tag).hasMatch();
}
QString hostArchitecture() {
    struct utsname name;
    return uname(&name) == 0 ? QString::fromLatin1(name.machine) : QString();
}
static Selection fail(const QString &message) { Selection result; result.error = message; return result; }
Selection select(const QJsonObject &release, const QJsonObject &manifest, const QString &arch, bool allowPrerelease) {
    const QString tag = release.value("tag_name").toString();
    if (!validTag(tag)) return fail("Latest release tag '" + tag + "' is not vYYYY.MM.DD-<sha7>.");
    if (release.value("draft").toBool()) return fail("Release " + tag + " is a draft.");
    if ((release.value("prerelease").toBool() || manifest.value("prerelease").toBool()) && !allowPrerelease) return fail("Release " + tag + " is a prerelease; opt in to use it.");
    if (manifest.value("schema").toInt() != 1) return fail("manifest.json schema " + manifest.value("schema").toVariant().toString() + " is not supported.");
    if (manifest.value("version").toString() != tag) return fail("manifest.json version does not match release " + tag + ".");
    if (arch.isEmpty()) return fail("Cannot determine the host architecture.");
    const QJsonValue entry = manifest.value("artifacts").toObject().value(arch);
    if (!entry.isObject()) return fail("Release " + tag + " has no runtime for " + arch + ".");
    const QJsonObject object = entry.toObject();
    Artifact artifact{object.value("file").toString(), object.value("url").toString(), object.value("sha256").toString().toLower(), object.value("install_root").toString(), object.value("launcher").toString(),
                      object.value("size").toInteger(), object.value("unpacked_size").toInteger()};
    if (artifact.installRoot != installRoot || artifact.launcher != launcherPath) return fail("manifest.json install_root/launcher are not " + QString(installRoot) + " and " + launcherPath + ".");
    if (artifact.file != "darling-runtime-" + tag + "-linux-" + arch + ".tar.zst") return fail("manifest.json file name " + artifact.file + " does not match the release and architecture.");
    static const QRegularExpression hex("^[0-9a-f]{64}$");
    if (!hex.match(artifact.sha256).hasMatch()) return fail("manifest.json has no valid SHA-256 for " + artifact.file + ".");
    if (artifact.unpackedSize <= 0) return fail("manifest.json has no unpacked_size for " + artifact.file + ".");
    if (artifact.size <= 0) return fail("manifest.json has no size for " + artifact.file + ".");
    const QUrl url(artifact.url, QUrl::StrictMode);
    static const QStringList downloadHosts{"github.com", "objects.githubusercontent.com"};
    if (!url.isValid() || url.scheme() != "https" || !downloadHosts.contains(url.host()) || url.port() != -1 || !url.userInfo().isEmpty())
        return fail("manifest.json url for " + artifact.file + " is not an https download from GitHub.");
    bool listed = false;
    for (const auto &value : release.value("assets").toArray()) {
        const auto asset = value.toObject();
        if (asset.value("name").toString() != artifact.file) continue;
        listed = true;
        if (asset.value("browser_download_url").toString() != artifact.url) return fail("manifest.json url differs from the release asset URL for " + artifact.file + ".");
        const QString digest = asset.value("digest").toString();
        if (!digest.isEmpty() && digest.toLower() != "sha256:" + artifact.sha256) return fail("SHA-256 in manifest.json differs from the GitHub digest of " + artifact.file + ".");
    }
    if (!listed) return fail("Release " + tag + " does not list " + artifact.file + ".");
    Selection result; result.tag = tag; result.artifact = artifact; return result;
}
QString attestedSourceError(const QByteArray &verifyOutput, const QString &tag) {
    if (!validTag(tag)) return "not a release tag: " + tag;
    const QString sha7 = tag.mid(12, 7);  // vYYYY.MM.DD- is 12 characters
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(verifyOutput, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray() || document.array().isEmpty()) return "gh attestation verify printed no attestation to check against " + tag;
    for (const auto &value : document.array()) {
        const QString digest = value.toObject().value("verificationResult").toObject().value("signature").toObject().value("certificate").toObject().value("sourceRepositoryDigest").toString();
        if (!digest.startsWith(sha7)) return "attestation is for source commit " + digest + ", not the commit " + sha7 + " named by " + tag;
    }
    return {};
}
QString verifyAttestation(const QString &gh, const QString &archive, const QString &repo, const QString &tag, Cancelled cancelled) {
    if (gh.isEmpty()) return "gh is required to verify the build attestation; install GitHub CLI or build from source";
    if (repo != repository) return "runtime repository is not the trusted production repository";
    QProcess process;
    process.start(gh, {"attestation", "verify", archive, "--repo", repo, "--signer-workflow", signerWorkflow, "--source-ref", signerSourceRef, "--deny-self-hosted-runners", "--format", "json"});
    QByteArray verified;
    const QString error = finish(process, 120000, cancelled, &verified);
    if (!error.isEmpty()) return "attestation verification failed: " + error;
    return attestedSourceError(verified, tag);
}
QString copyAndHash(const QString &archive, const QString &copy, QString *error, const Cancelled &cancelled, qint64 maxBytes) {
    const int fd = ::open(QFile::encodeName(archive).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);  // O_NONBLOCK: opening a FIFO must not wait for a writer
    if (fd < 0) { *error = "cannot open " + archive + (errno == ELOOP ? QString(": it is a symlink") : ": " + QString::fromLocal8Bit(strerror(errno))); return {}; }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) { ::close(fd); *error = archive + " is not a regular file"; return {}; }
    if (info.st_size > maxBytes) { ::close(fd); *error = archive + " is larger than " + QString::number(maxBytes) + " bytes"; return {}; }
    QFile source;
    if (!source.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) { ::close(fd); *error = "cannot read " + archive; return {}; }
    // Copy only the length it had when opened, so a file that keeps growing cannot fill the disk.
    qint64 remaining = info.st_size;
    QFile out(copy);
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) { *error = "cannot create " + copy + ": " + out.errorString(); return {}; }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray buffer(1 << 20, Qt::Uninitialized);
    qint64 read = 0;
    while (remaining > 0 && (read = source.read(buffer.data(), qMin<qint64>(buffer.size(), remaining))) > 0) {
        if (cancelled && cancelled()) { *error = "Cancelled"; return {}; }
        remaining -= read;
        hash.addData(QByteArrayView(buffer.constData(), read));
        if (out.write(buffer.constData(), read) != read) { *error = "cannot write " + copy + ": " + out.errorString(); return {}; }
    }
    if (read < 0 || remaining > 0) { *error = "cannot read " + archive + ": " + source.errorString(); return {}; }
    if (!out.flush()) { *error = "cannot write " + copy + ": " + out.errorString(); return {}; }
    return hash.result().toHex();
}
const Layout &runtimeLayout() {
    static const Layout layout{installRoot, launcherPath, runtimeMarker, symlinkTargetError};
    return layout;
}
const Layout &nightlyLayout() {
    static const Layout layout{"opt/darling", "opt/darling/bin/darling", "opt/darling/libexec/darling/private/etc", nightlySymlinkError, true,
                               {{"opt/darling/bin/darling", S_ISUID}, {"opt/darling/libexec/darling/usr/bin/write", S_ISGID},
                                {"opt/darling/libexec/darling/private/tmp", S_ISVTX}, {"opt/darling/libexec/darling/private/var/tmp", S_ISVTX}}};
    return layout;
}
// The root itself, anything below it, and the folders leading to it.
static bool insideRoot(const Layout &layout, const QString &path) {
    const QString root = layout.root;
    return path == root || path.startsWith(root + '/') || root.startsWith(path + '/') || (layout.merged && path == ".");
}
// The only absolute symlinks a runtime may contain: exactly the 15 in the R1 pilot image
// (ci-binaries/local-pkg/darling-runtime-v0.test-linux-aarch64.tar.zst, `tar --zstd -tvf`). They resolve inside
// the guest root at run time. A new one in a future image must be reviewed and added here.
static const struct { const char *link, *target; } absoluteSymlinks[] = {
    {"usr/local/libexec/darling/usr/bin/erb", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/erb"},
    {"usr/local/libexec/darling/usr/bin/gem", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/gem"},
    {"usr/local/libexec/darling/usr/bin/irb", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/irb"},
    {"usr/local/libexec/darling/usr/bin/rake", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/rake"},
    {"usr/local/libexec/darling/usr/bin/rdoc", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/rdoc"},
    {"usr/local/libexec/darling/usr/bin/ri", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/ri"},
    {"usr/local/libexec/darling/usr/bin/ruby", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/ruby"},
    {"usr/local/libexec/darling/usr/lib/libcom_err.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libdes425.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libgssapi_krb5.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libk5crypto.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libkrb4.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libkrb5.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libkrb524.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
    {"usr/local/libexec/darling/usr/lib/libkrb5support.dylib", "/System/Library/Frameworks/Kerberos.framework/Kerberos"},
};
static QString relativeTargetError(const QString &root, const QString &link, const QString &target) {
    // Only leading ".." may climb, and only from the link's own folder, whose parents are real folders because
    // nothing is extracted below a symlink. A ".." after a name could climb out of a symlinked folder instead.
    const QStringList parts = target.split('/');
    qsizetype climb = 0;
    while (climb < parts.size() && parts[climb] == "..") ++climb;
    for (qsizetype i = climb; i < parts.size(); ++i)
        if (parts[i].isEmpty() || parts[i] == "." || parts[i] == ".." || parts[i].contains('\\')) return "symlink " + link + " has an unsupported target: " + target;
    const QString resolved = QDir::cleanPath(link.section('/', 0, -2) + '/' + target);
    if (resolved != root && !resolved.startsWith(root + '/')) return "symlink " + link + " points outside " + root + ": " + target;
    return {};
}
static QString notAllowed(const QString &link, const QString &target) { return "symlink " + link + " has an absolute target that is not on the allow-list: " + target; }
QString symlinkTargetError(const QString &link, const QString &target) {
    if (!target.startsWith('/')) return relativeTargetError(installRoot, link, target);
    for (const auto &allowed : absoluteSymlinks)
        if (link == allowed.link && target == allowed.target) return {};
    return notAllowed(link, target);
}
QString nightlySymlinkError(const QString &link, const QString &target) {
    if (!target.startsWith('/')) return relativeTargetError("opt/darling", link, target);
    const QString guest = "opt/darling/libexec/darling/";
    if (!link.startsWith(guest)) return notAllowed(link, target);
    if (target == "/") return link == guest + "Volumes/DarlingEmulatedDrive" ? QString() : notAllowed(link, target);
    // cleanPath resolves "..", so this also refuses a target that climbs out of an allowed folder.
    if (target != QDir::cleanPath(target)) return notAllowed(link, target);
    for (const char *folder : {"/Volumes/SystemRoot/", "/System/Library/Frameworks/"})
        if (target.startsWith(folder)) return {};
    for (const char *exact : {"/usr/share/zoneinfo", "/proc/self/mounts", "/dev/log"})
        if (target == exact) return {};
    return notAllowed(link, target);
}
QString vetMembers(const QStringList &listing, qint64 *regularBytes, Cancelled cancelled) {
    return vetArchives(runtimeLayout(), {listing}, regularBytes, cancelled);
}
QString vetArchives(const Layout &layout, const QList<QStringList> &listings, qint64 *regularBytes, Cancelled cancelled) {
    // Owners must be numeric: tar prints uname/gname unescaped, so a name with spaces could shift the path column.
    // Devices list "major,minor" in the size column; they must parse so they are refused as devices below.
    static const QRegularExpression row(R"(^(\S)(\S{9})\s+\d+/\d+\s+(\d+|\d+,\s*\d+)\s+\d{4}-\d\d-\d\d\s\d\d:\d\d\s(.+)$)");
    QSet<QString> symlinks, created;  // created: members and the folders tar makes on the way to them
    QHash<QString, bool> seen;  // merged only: member path -> is a folder
    QHash<QString, QString> folded;  // merged only: case-folded member or folder path -> as listed
    QString error;
    qint64 total = 0, members = 0;
    for (const QStringList &listing : listings) for (const QString &line : listing) {
        if (cancelled && cancelled()) return "Cancelled";
        if (line.isEmpty()) continue;
        if (++members > maxArchiveMembers) return "archive has more than " + QString::number(maxArchiveMembers) + " members";
        const auto match = row.match(line);
        if (!match.hasMatch()) return "unparsable archive member: " + line;
        const QChar type = match.captured(1).at(0);
        QString path = match.captured(4);
        QString target;
        if (type == QLatin1Char('l')) {
            if (path.count(" -> ") != 1) return "archive symlink name or target contains ' -> ': " + path;
            target = path.section(" -> ", 1); path = path.section(" -> ", 0, 0);
        }
        else if (path.contains(" -> ")) return "archive member name contains ' -> ': " + path;
        if (path.contains('\\')) return "archive member name needs escaping: " + path;
        if (type == QLatin1Char('h') || type == QLatin1Char('c') || type == QLatin1Char('b') || type == QLatin1Char('p'))
            return "archive contains a hard link or device member: " + path;
        if (type != QLatin1Char('-') && type != QLatin1Char('d') && type != QLatin1Char('l')) return "unsupported archive member type: " + line;
        if (type == QLatin1Char('-')) {
            bool ok = false; const qint64 size = match.captured(3).toLongLong(&ok);
            if (!ok || size > std::numeric_limits<qint64>::max() - total) return "archive member size is out of range: " + line;
            total += size;
        }
        if (path.startsWith('/') || path.split('/').contains("..")) return "archive member escapes the runtime folder: " + path;
        path = QDir::cleanPath(path);
        if (path.toUtf8().size() > maxMemberPathBytes) return "archive member path is longer than " + QString::number(maxMemberPathBytes) + " bytes: " + path.left(200);
        if (!insideRoot(layout, path)) return "archive member is outside " + QString(layout.root) + ": " + path;
        if (layout.merged) {
            const bool folder = type == QLatin1Char('d');
            if (!folder && (path == "." || QString(layout.root).startsWith(path + '/'))) return "archive member replaces a parent of the runtime folder: " + path;
            const auto earlier = seen.constFind(path);
            if (earlier != seen.constEnd() && !(folder && *earlier)) return "archive member is listed twice: " + path;
            seen.insert(path, folder);
            const QString perm = match.captured(2);
            const unsigned bits = (QString("sS").contains(perm[2]) ? S_ISUID : 0) | (QString("sS").contains(perm[5]) ? S_ISGID : 0) | (QString("tT").contains(perm[8]) ? S_ISVTX : 0);
            if (bits && layout.specialBits.value(path) != bits) return "archive member has an unexpected setuid, setgid or sticky bit: " + path;
        }
        // The path itself and each of its ancestors, so the check stays linear in the number of members.
        for (qsizetype end = path.size(); end > 0; end = path.lastIndexOf('/', end - 1)) {
            const QString prefix = path.left(end);
            if (symlinks.contains(prefix)) return "archive writes through the symlink " + prefix + ": " + path;
            // On a case-folding filesystem such names are one file, so the second could write through the first's link.
            if (layout.merged && !created.contains(prefix)) {
                const QString fold = prefix.toCaseFolded();
                const auto other = folded.constFind(fold);
                if (other != folded.constEnd()) return "archive names differ only by case: " + *other + " and " + prefix;
                folded.insert(fold, prefix);
            }
            created.insert(prefix);
        }
        if (created.size() > maxArchiveMembers) return "archive creates more than " + QString::number(maxArchiveMembers) + " files and folders";
        if (type == QLatin1Char('l')) {
            for (const QString protectedPath : {QString(layout.launcher), QString(layout.marker)})
                if (protectedPath == path || protectedPath.startsWith(path + '/')) return "archive symlink replaces part of the runtime layout: " + path;
            error = layout.linkError(path, target);
            if (!error.isEmpty()) return "archive " + error;
            symlinks.insert(path);
        }
    }
    // Also catches a symlink listed, or in a later archive, after what lies below it.
    for (auto member = seen.keyBegin(); member != seen.keyEnd(); ++member)
        for (qsizetype end = member->lastIndexOf('/'); end > 0; end = member->lastIndexOf('/', end - 1))
            if (symlinks.contains(member->left(end))) return "archive writes through the symlink " + member->left(end) + ": " + *member;
    if (regularBytes) *regularBytes = total;
    return {};
}
QString runtimeLayoutError(const QString &dir, const Layout &layout) {
    const QString root = QFileInfo(dir).canonicalFilePath();
    if (root.isEmpty()) return dir + " does not exist";
    const char *launcherPath = layout.launcher;
    for (const char *relative : {layout.root, layout.marker, layout.launcher})
        if (QFileInfo(dir + "/" + relative).canonicalFilePath() != root + "/" + relative) return QString(relative) + " is missing or leaves the runtime folder through a symlink";
    struct stat launcher;
    if (lstat(QFile::encodeName(dir + "/" + launcherPath).constData(), &launcher) != 0 || !S_ISREG(launcher.st_mode)) return QString(launcherPath) + " is not a regular file";
    // A hard link could be to the host's setuid darling; installArchive never produces either.
    if (launcher.st_nlink != 1) return QString(launcherPath) + " has another hard link";
    if (launcher.st_mode & (S_ISUID | S_ISGID)) return QString(launcherPath) + " is setuid or setgid";
    if (!QFileInfo(dir + "/" + launcherPath).isExecutable()) return QString(launcherPath) + " is not an executable regular file";
    return {};
}
QString extractedTreeError(const QString &dir, Cancelled cancelled, const Layout &layout) {
    const QDir base(dir);
    QDirIterator entries(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        if (cancelled && cancelled()) return "Cancelled";
        const QString path = entries.next(), relative = base.relativeFilePath(path);
        if (!insideRoot(layout, relative)) return "extracted entry is outside " + QString(layout.root) + ": " + relative;
        struct stat info;
        if (lstat(QFile::encodeName(path).constData(), &info) != 0) return "cannot inspect extracted entry " + relative;
        // QDirIterator silently skips a folder it cannot open, so such a folder would hide its contents from this walk.
        if (S_ISDIR(info.st_mode) && (info.st_mode & S_IRWXU) != S_IRWXU) return "extracted folder is not readable, writable and searchable by its owner: " + relative;
        if (S_ISLNK(info.st_mode)) {
            QByteArray target(PATH_MAX, '\0');
            const ssize_t length = readlink(QFile::encodeName(path).constData(), target.data(), target.size());
            if (length < 0 || length >= target.size()) return "cannot read extracted symlink " + relative;
            target.truncate(length);
            const QString error = layout.linkError(relative, QFile::decodeName(target));
            if (!error.isEmpty()) return "extracted " + error;
            continue;
        }
        if (layout.merged && (info.st_mode & S_ISVTX)) return "extracted entry is sticky: " + relative;
        if (S_ISDIR(info.st_mode)) continue;
        if (!S_ISREG(info.st_mode)) return "extracted entry is not a file, folder or symlink: " + relative;
        if (info.st_nlink != 1) return "extracted file has another hard link: " + relative;
        if (info.st_mode & (S_ISUID | S_ISGID)) return "extracted file is setuid or setgid: " + relative;
    }
    return runtimeLayoutError(dir, layout);
}
// Bytes in regular files below dir; symlinks are not followed. No value means cancellation.
static std::optional<qint64> regularFileBytes(const QString &dir, const Cancelled &cancelled) {
    qint64 total = 0;
    QDirIterator entries(dir, QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        if (cancelled && cancelled()) return std::nullopt;
        entries.next();
        const auto size = entries.fileInfo().size();
        if (size > std::numeric_limits<qint64>::max() - total) return std::numeric_limits<qint64>::max();
        total += size;
    }
    return total;
}
bool removeStaging(const QString &staging) {
    const QFileInfo info(staging);
    const SafeFs::Fd parent(::open(QFile::encodeName(info.path()).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    QString ignored;
    return parent.fd >= 0 && SafeFs::removeTree(parent.fd, QFile::encodeName(info.fileName()).constData(), &ignored);
}
// Removes .archive-XXXXXX copies and <tag>.partial (or nightly-*.partial) staging folders this user owns (not symlinks) left by a killed
// install; the caller must hold .archive.lock exclusively, so no install is running.
static void removeStaleArchiveCopies(const QString &runtimesRoot) {
    static const QRegularExpression name(R"(\A(\.archive-[A-Za-z0-9]{6}|v\d{4}\.\d\d\.\d\d-[0-9a-f]{7}(-r\d+)?\.partial|nightly-\d{8}-[0-9a-f]{10}\.partial)\z)");
    for (const QString &entry : QDir(runtimesRoot).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        struct stat info;
        const QString path = runtimesRoot + "/" + entry;
        // A kill after publishing leaves the marker, an empty folder; rmdir cannot take anything else with it.
        // The partial tree sorts before its marker, so a marker is also dropped right after its tree.
        if (entry.startsWith("nightly-") && entry.endsWith(".partial.made") && !QFileInfo::exists(path.chopped(5))) ::rmdir(QFile::encodeName(path).constData());
        if (!name.match(entry).hasMatch() || lstat(QFile::encodeName(path).constData(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != getuid()) continue;
        // A nightly partial is only the launcher's own if the installer left its marker beside it.
        if (entry.startsWith("nightly-") && !QFileInfo(path + ".made").isDir()) continue;
        removeStaging(path);
    }
}
bool syncFilesystem(const QString &dir) {
    const int fd = ::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool synced = fd >= 0 && syncfs(fd) == 0;
    if (fd >= 0) ::close(fd);
    return synced;
}
RuntimesLock::~RuntimesLock() { if (fd >= 0) ::close(fd); }
QString lockRuntimes(const QString &runtimesRoot, const QString &what, RuntimesLock &lock) {
    // Every install holds .archive.lock shared; whoever gets it exclusively knows no other install is running, so
    // any .archive-* left is from a killed install and can go.
    lock.fd = ::open(QFile::encodeName(runtimesRoot + "/.archive.lock").constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock.fd < 0) return "cannot open " + runtimesRoot + "/.archive.lock: " + QString::fromLocal8Bit(strerror(errno));
    if (flock(lock.fd, LOCK_EX | LOCK_NB) == 0) removeStaleArchiveCopies(runtimesRoot);
    if (flock(lock.fd, LOCK_SH | LOCK_NB) != 0) return "another install of " + what + " or another release is cleaning archive copies; retry the installation";
    return {};
}
QString extractInto(const QStringList &arguments, const QString &staging, qint64 limit, const Cancelled &cancelled) {
    if (QFile::encodeName(staging).size() + 1 + maxMemberPathBytes >= PATH_MAX) return "the folder path is too long to extract into: " + staging;
    QProcess extract;
    extract.setProcessEnvironment(tarEnvironment());
    extract.start("tar", arguments + QStringList{"-C", staging, "--no-same-owner", "--no-same-permissions", "--no-overwrite-dir"});
    // Defence in depth against a tar or decompressor bug: the listing check already bounds what GNU tar writes.
    // Each scan stats the whole tree (tens of ms for the full image), hence the 2 s interval.
    QElapsedTimer clock, scan; clock.start(); scan.start();
    qint64 outputBytes = 0;
    do {
        extract.waitForFinished(100);
        outputBytes += extract.readAllStandardOutput().size() + extract.readAllStandardError().size();
        QString stop;
        if (cancelled && cancelled()) stop = "Cancelled";
        else if (clock.elapsed() > 1800000) stop = "extraction timed out";
        else if (outputBytes > 64 * 1024 * 1024) stop = "extraction output limit exceeded";
        else if (extract.error() == QProcess::FailedToStart) stop = "extraction failed to start";
        else if (extract.state() != QProcess::NotRunning && scan.elapsed() >= 2000) {
            const auto written = regularFileBytes(staging, cancelled);
            if (!written) stop = "Cancelled";
            else if (*written > limit) stop = "extraction wrote more than " + QString::number(limit) + " bytes";
            scan.restart();
        }
        if (!stop.isEmpty()) { extract.kill(); extract.waitForFinished(5000); return stop; }
    } while (extract.state() != QProcess::NotRunning);
    const auto written = regularFileBytes(staging, cancelled);
    if (!written) return "Cancelled";
    if (*written > limit) return "extraction wrote more than " + QString::number(limit) + " bytes";
    if (extract.exitStatus() != QProcess::NormalExit || extract.exitCode() != 0) return "extraction exited unsuccessfully";
    return {};
}
static QString install(const QString &archive, const QString &sha256, const QString &runtimesRoot, const QString &tag, const QString &gh, const QString &repo, qint64 unpackedSize, Cancelled cancelled) {
    if (cancelled && cancelled()) return "Cancelled";
    if (!validTag(tag)) return "not a release tag: " + tag;
    if (unpackedSize <= 0) return "release has no unpacked size";
    if (unpackedSize > std::numeric_limits<qint64>::max() - extractionSlack) return "release unpacked size is out of range";
    if (sha256.isEmpty()) return "release asset has no SHA-256 digest";
    if (!QDir().mkpath(runtimesRoot)) return "cannot create " + runtimesRoot;
    RuntimesLock lock;
    const QString locked = lockRuntimes(runtimesRoot, tag, lock);
    if (!locked.isEmpty()) return locked;
    // A 0700 folder only this user can write: the copy in it cannot be swapped between hashing and extraction.
    const QTemporaryDir privateDir(runtimesRoot + "/.archive-XXXXXX");
    if (!privateDir.isValid()) return "cannot create a private folder in " + runtimesRoot + ": " + privateDir.errorString();
    const QString copy = privateDir.filePath("runtime.tar.zst");
    QString error;
    const QString actual = copyAndHash(archive, copy, &error, cancelled);
    if (!error.isEmpty()) return error;
    if (actual.compare(sha256, Qt::CaseInsensitive) != 0) return "SHA-256 mismatch for " + archive + ": expected " + sha256 + ", got " + actual;
    error = verifyAttestation(gh, copy, repo, tag, cancelled);
    if (!error.isEmpty()) return error;
    const QString target = runtimesRoot + "/" + tag;
    if (QFileInfo::exists(target)) return target + " already exists";
    QProcess list;
    list.setProcessEnvironment(tarEnvironment());
    list.start("tar", {"--zstd", "--quoting-style=escape", "--numeric-owner", "-tvf", copy});
    QByteArray listing;
    error = finish(list, 600000, cancelled, &listing);
    if (!error.isEmpty()) return "cannot list archive: " + error;
    qint64 listedBytes = 0;
    error = vetMembers(QString::fromUtf8(listing).split('\n'), &listedBytes, cancelled);
    if (!error.isEmpty()) return error;
    if (listedBytes > unpackedSize) return "archive unpacks to " + QString::number(listedBytes) + " bytes, more than the " + QString::number(unpackedSize) + " in manifest.json";
    const QString staging = target + ".partial";
    // mkdir fails when the folder exists, so creating staging is the exclusive claim on this tag.
    if (!QDir().mkdir(staging)) return "cannot create " + staging + ": another install of " + tag + " is running, or an earlier one left it behind";
    // Staging is ours from here on; removing it on failure lets a retry claim it again. Symlinks are removed, not followed.
    auto abandon = [&](const QString &reason) { return removeStaging(staging) ? reason : reason + "; cannot remove " + staging + ", remove it by hand"; };
    if (QFileInfo::exists(target)) return abandon(target + " already exists");
    error = extractInto({"--zstd", "-xf", copy}, staging, unpackedSize + extractionSlack, cancelled);
    if (!error.isEmpty()) return abandon(error);
    error = extractedTreeError(staging, cancelled);
    if (!error.isEmpty()) return abandon(error);
    if (cancelled && cancelled()) return abandon("Cancelled");
    if (!syncFilesystem(staging)) return abandon("cannot write " + staging + " to disk");
    if (!QDir().rename(staging, target)) return abandon("cannot move " + staging + " to " + target);
    return {};
}
InstallResult installArchive(const QString &archive, const QString &sha256, const QString &runtimesRoot, const QString &tag, const QString &gh, const QString &repo, qint64 unpackedSize, Cancelled cancelled) {
    // Latched, so the status below does not depend on the caller's callback staying true, and not on the message,
    // which can contain archive member names.
    bool wasCancelled = false;
    const Cancelled latched = [&] { return wasCancelled = wasCancelled || (cancelled && cancelled()); };
    InstallResult result;
    result.error = install(archive, sha256, runtimesRoot, tag, gh, repo, unpackedSize, latched);
    result.status = result.error.isEmpty() ? InstallStatus::Installed : (wasCancelled ? InstallStatus::Cancelled : InstallStatus::Failed);
    return result;
}
}
