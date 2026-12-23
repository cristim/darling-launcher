// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixbuilder.h"
#include "discovery.h"
#include "releases.h"
#include "log.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <limits>

namespace {
QJsonObject readJson(const QString &path) { QFile file(path); if (!file.open(QIODevice::ReadOnly)) return {}; return QJsonDocument::fromJson(file.readAll()).object(); }
QString sha256File(const QString &path) { QFile f(path); if (!f.open(QIODevice::ReadOnly)) return {}; return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256).toHex(); }
// Python's tarfile can write member names and owner names that GNU tar would not produce itself.
const char *archiveWriter = R"(
import io, json, sys, tarfile
out, spec = sys.argv[1], json.loads(sys.argv[2])
with tarfile.open(out, "w", format=tarfile.GNU_FORMAT) as archive:
    for member in spec:
        info = tarfile.TarInfo(member["name"]); info.mtime = 1760000000; info.uname = member.get("uname", "u"); info.gname = member.get("gname", "g")
        info.mode = int(member.get("mode", "755" if member.get("type") == "dir" else "644"), 8); data = b""
        if member.get("type") == "dir": info.type = tarfile.DIRTYPE
        elif member.get("type") == "link": info.type = tarfile.SYMTYPE; info.linkname = member["target"]
        elif member.get("type") in ("chr", "blk", "fifo"): info.type = {"chr": tarfile.CHRTYPE, "blk": tarfile.BLKTYPE, "fifo": tarfile.FIFOTYPE}[member["type"]]; info.devmajor, info.devminor = 1, 3
        else: data = bytes(member["zeros"]) if "zeros" in member else member.get("data", "x").encode(); info.size = len(data)
        archive.addfile(info, io.BytesIO(data))
)";
// Writes <dir>/<name>.tar.zst; members are {name, type: file|dir|link|chr|blk|fifo, target, gname, mode, data, zeros}.
QString makeArchive(const QString &dir, const QString &name, const QJsonArray &members) {
    const QString tar = dir + "/" + name + ".tar", zst = tar + ".zst";
    if (QProcess::execute("python3", {"-c", archiveWriter, tar, QJsonDocument(members).toJson(QJsonDocument::Compact)}) != 0) return {};
    if (QProcess::execute("zstd", {"-q", "-f", "--rm", tar, "-o", zst}) != 0) return {};
    return zst;
}
// Large enough for every fixture; tests of the limit pass their own.
constexpr qint64 roomyUnpackedSize = qint64(1) << 30;
QJsonObject dirMember(const QString &name) { return {{"name", name}, {"type", "dir"}}; }
QJsonObject fileMember(const QString &name) { return {{"name", name}}; }
QJsonObject linkMember(const QString &name, const QString &target) { return {{"name", name}, {"type", "link"}, {"target", target}}; }
// The skeleton every installable fixture needs.
QJsonArray runtimeMembers() {
    QJsonArray members;
    for (const char *dir : {"usr", "usr/local", "usr/local/bin", "usr/local/libexec", "usr/local/libexec/darling", "usr/local/libexec/darling/private", "usr/local/libexec/darling/private/etc"}) members.append(dirMember(dir));
    auto launcher = fileMember("usr/local/bin/darling"); launcher["mode"] = "755";
    members.append(launcher); return members;
}
// Stand-ins for a host /usr/local runtime: <root>/hostlocal and <root>/hostroot/local, each with bin/darling and the marker.
bool makeHostRuntimes(const QString &root) {
    for (const QString &host : {root + "/hostroot/local", root + "/hostlocal"}) {
        if (!QDir().mkpath(host + "/bin") || !QDir().mkpath(host + "/libexec/darling/private/etc")) return false;
        QFile launcher(host + "/bin/darling"); if (!launcher.open(QIODevice::WriteOnly)) return false; launcher.close();
        if (!launcher.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
    }
    return true;
}
// Points HOME at a test folder and restores the previous value however the test function exits.
struct HomeOverride { QByteArray previous = qgetenv("HOME"); explicit HomeOverride(const QString &home) { qputenv("HOME", home.toUtf8()); } ~HomeOverride() { qputenv("HOME", previous); } };
QString writeScript(const QString &path, const QString &body) {
    QFile f(path); if (!f.open(QIODevice::WriteOnly)) return {};
    f.write(("#!/bin/sh\n" + body + "\n").toUtf8()); f.close();
    return f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner) ? path : QString();
}
// What `gh attestation verify --format json` prints for a build of the commit whose sha7 is in $GH_STUB_SHA7.
const QString ghAttests = "printf '[{\"verificationResult\":{\"signature\":{\"certificate\":{\"sourceRepositoryDigest\":\"%s0000000000000000000000000000000000\"}}}}]' \"$GH_STUB_SHA7\"";
// installArchive with the stub gh attesting the commit named by the tag.
QString installAttested(const QString &archive, const QString &sha256, const QString &runtimesRoot, const QString &tag, const QString &gh, const QString &repo, qint64 unpackedSize, LauncherReleases::Cancelled cancelled = {}) {
    qputenv("GH_STUB_SHA7", tag.mid(12, 7).toUtf8());
    return LauncherReleases::installArchive(archive, sha256, runtimesRoot, tag, gh, repo, unpackedSize, cancelled).error;
}
}
static QString sha256(const QString &path) {
    QFile file(path); if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
}
class PrefixTest : public QObject {
    Q_OBJECT
    QTemporaryDir isolatedHome;
private slots:
    void logRecordsBuilderOutputUnderDataFolder() {
        LauncherLog::write("test", "first line\nsecond line");
        QCOMPARE(LauncherLog::path(), QDir::homePath() + "/.darling-launcher/logs/launcher.log");
        QFile log(LauncherLog::path()); QVERIFY(log.open(QIODevice::ReadOnly)); const QString text = QString::fromUtf8(log.readAll());
        QVERIFY(text.contains("[test] first line")); QVERIFY(text.contains("[test] second line"));
    }
    void initTestCase() { QVERIFY(isolatedHome.isValid()); qputenv("HOME", isolatedHome.path().toUtf8()); qputenv("DARLING_LAUNCHER_LOCK_DIR", (isolatedHome.path() + "/locks").toUtf8()); }
    void heavyBuildLockIsPrivatePerUser() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QByteArray previousOverride = qgetenv("DARLING_LAUNCHER_LOCK_DIR"), previousRuntime = qgetenv("XDG_RUNTIME_DIR");
        auto restore = qScopeGuard([=] { qputenv("DARLING_LAUNCHER_LOCK_DIR", previousOverride); qputenv("XDG_RUNTIME_DIR", previousRuntime); });
        qunsetenv("DARLING_LAUNCHER_LOCK_DIR"); qputenv("XDG_RUNTIME_DIR", temporary.path().toUtf8());
        QString error; const QString directory = temporary.path() + "/darling-launcher";
        QCOMPARE(LauncherPrefix::heavyBuildLock(&error), directory + "/darling-heavy-build.lock");
        QCOMPARE(QFileInfo(directory).permissions() & (QFile::WriteGroup | QFile::WriteOther | QFile::ReadOther | QFile::ExeOther), QFile::Permissions());
        // A directory another user could have planted entries in, or a symlink to one, is refused.
        QVERIFY(QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::WriteOther | QFile::ExeOther | QFile::ReadOther));
        QVERIFY(LauncherPrefix::heavyBuildLock(&error).isEmpty()); QVERIFY(error.contains(directory));
        QVERIFY(QDir(directory).removeRecursively()); QVERIFY(QDir().mkpath(temporary.path() + "/elsewhere")); QVERIFY(QFile::link(temporary.path() + "/elsewhere", directory));
        QVERIFY(LauncherPrefix::heavyBuildLock(&error).isEmpty());
        // The override is honoured as is, under the same ownership rules.
        qputenv("DARLING_LAUNCHER_LOCK_DIR", (temporary.path() + "/override").toUtf8());
        QCOMPARE(LauncherPrefix::heavyBuildLock(&error), temporary.path() + "/override/darling-heavy-build.lock");
        qputenv("DARLING_LAUNCHER_LOCK_DIR", "relative/locks"); QVERIFY(LauncherPrefix::heavyBuildLock(&error).isEmpty());
        qunsetenv("DARLING_LAUNCHER_LOCK_DIR"); qunsetenv("XDG_RUNTIME_DIR"); QVERIFY(LauncherPrefix::heavyBuildLock(&error).isEmpty()); QVERIFY(error.contains("XDG_RUNTIME_DIR"));
    }
    void independentClone() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString git = QStandardPaths::findExecutable("git"); QVERIFY(!git.isEmpty());
        QString original = temporary.path() + "/source", destination = temporary.path() + "/clone with spaces";
        QCOMPARE(QProcess::execute(git, {"init", original}), 0);
        QProcess clone;
        clone.start(git, LauncherDiscovery::cloneArguments(original, destination));
        QVERIFY(clone.waitForFinished()); QCOMPARE(clone.exitCode(), 0);
        QVERIFY(QFileInfo::exists(destination + "/.git"));
        clone.start(git, LauncherDiscovery::cloneArguments(original, destination));
        QVERIFY(clone.waitForFinished()); QVERIFY(clone.exitCode() != 0);
        QVERIFY(QFileInfo::exists(original + "/.git"));
    }
    void runtimeArchiveInstall() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        auto run = [&](const QStringList &args) { QProcess p; p.setWorkingDirectory(root); p.start(args.first(), args.mid(1)); QVERIFY2(p.waitForFinished(30000) && p.exitCode() == 0, qPrintable(p.readAllStandardError())); };
        QVERIFY(QDir().mkpath(root + "/good/usr/local/bin")); QVERIFY(QDir().mkpath(root + "/good/usr/local/libexec/darling/private/etc")); QVERIFY(QDir().mkpath(root + "/evil"));
        { QFile f(root + "/good/usr/local/bin/darling"); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("x"); }
        QVERIFY(QFile::setPermissions(root + "/good/usr/local/bin/darling", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(QFile::link("bin/darling", root + "/good/usr/local/libz"));
        run({"tar", "--zstd", "-cf", "good.tar.zst", "-C", "good", "usr"});
        QVERIFY(QFile::link("/etc", root + "/evil/dir")); { QFile f(root + "/evil/payload"); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("x"); }
        run({"tar", "--zstd", "-cf", "through.tar.zst", "-C", "evil", "--transform", "s,^dir,usr/local/dir,", "--transform", "s,^payload,usr/local/dir/payload,", "dir", "payload"});
        run({"tar", "--zstd", "-cf", "escape.tar.zst", "-C", "evil", "--transform", "s,^payload,../payload,", "payload"});
        const QString link = "lrwxrwxrwx 0/0 0 2026-10-09 14:32 usr/local/dir -> bin", file = "-rw-r--r-- 0/0 1 2026-10-09 14:32 ";
        for (const char *path : {"usr/local/dir/payload", "./usr/local/dir/./payload", "usr/local/dir//payload"}) QVERIFY2(vetMembers({link, file + path}).contains("writes through the symlink"), path);
        QVERIFY(vetMembers({link, file + "usr/local/dir/sub/../payload"}).contains("escapes the runtime folder"));
        QVERIFY(vetMembers({link, file + "usr/local/other/payload"}).isEmpty());
        QVERIFY(vetMembers({"lrwxrwxrwx 0/0 0 2026-10-09 14:32 usr/local/a -> b -> /home/u/.ssh", file + "usr/local/a -> b/authorized_keys"}).contains("' -> '"));
        QVERIFY(vetMembers({file + "usr/local/a -> b"}).contains("' -> '"));
        QVERIFY(!vetMembers({file + "a\\nb"}).isEmpty());
        const QString ghOk = writeScript(root + "/gh-ok", "echo \"$@\" > '" + root + "/gh-args'; " + ghAttests), ghBad = writeScript(root + "/gh-bad", "echo untrusted >&2; exit 1"), repo = "VibeDarling/darling";
        QVERIFY(!ghOk.isEmpty()); QVERIFY(!ghBad.isEmpty());
        const auto digest = sha256File;
        const QString tag = "v2026.10.09-3721b65", good = root + "/good.tar.zst", runtimes = root + "/runtimes";
        QVERIFY(QDir().mkpath(root + "/linked/usr/local/bin")); QVERIFY(QFile::link("/usr/local/bin/darling", root + "/linked/usr/local/bin/darling"));
        run({"tar", "--zstd", "-cf", "linked.tar.zst", "-C", "linked", "usr"});
        const QString linked = root + "/linked.tar.zst";
        QVERIFY(installAttested(linked, digest(linked), runtimes, "v2026.10.09-aaaaaaa", ghOk, repo, roomyUnpackedSize).contains("runtime layout"));
        QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-aaaaaaa")); QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-aaaaaaa.partial"));
        QVERIFY(installAttested(good, digest(good), runtimes, "latest", ghOk, repo, roomyUnpackedSize).contains("not a release tag"));
        QVERIFY2(installAttested(good, QString(64, '0'), runtimes, tag, ghOk, repo, roomyUnpackedSize).contains("SHA-256 mismatch"), "digest");
        QVERIFY(installAttested(good, digest(good), runtimes, tag, ghBad, repo, roomyUnpackedSize).contains("attestation verification failed"));
        QVERIFY(installAttested(good, digest(good), runtimes, tag, {}, repo, roomyUnpackedSize).contains("gh is required"));
        QVERIFY(!QFileInfo::exists(runtimes + "/" + tag));
        for (const char *name : {"through", "escape"}) { const QString archive = root + "/" + name + ".tar.zst"; const QString error = installAttested(archive, digest(archive), runtimes, tag, ghOk, repo, roomyUnpackedSize); QVERIFY2(!error.isEmpty() && (error.contains("symlink") || error.contains("escapes")), name); QVERIFY(!QFileInfo::exists(runtimes + "/" + tag)); }
        QCOMPARE(installAttested(good, digest(good), runtimes, tag, ghOk, repo, roomyUnpackedSize), QString());
        QVERIFY(QFileInfo(runtimes + "/" + tag + "/usr/local/bin/darling").isFile());
        { QFile args(root + "/gh-args"); QVERIFY(args.open(QIODevice::ReadOnly)); QVERIFY(args.readAll().contains("--signer-workflow VibeDarling/darling/.github/workflows/release-binaries.yml")); }
        QVERIFY(QFileInfo(runtimes + "/" + tag + "/usr/local/libz").isSymLink());
        QVERIFY(installAttested(good, digest(good), runtimes, tag, ghOk, repo, roomyUnpackedSize).contains("already exists"));
        QJsonArray setuidMembers = runtimeMembers(); QJsonObject launcher = setuidMembers.last().toObject(); launcher.insert("mode", "4755"); setuidMembers.replace(setuidMembers.size() - 1, launcher);
        const QString setuid = makeArchive(root, "setuid", setuidMembers); QVERIFY(!setuid.isEmpty());
        QCOMPARE(installAttested(setuid, digest(setuid), runtimes, "v2026.10.09-000000c", ghOk, repo, roomyUnpackedSize), QString());
        QVERIFY(QFileInfo(runtimes + "/v2026.10.09-000000c/" + launcherPath).permissions() & QFile::ExeUser);
        struct stat info; QCOMPARE(::stat(QFile::encodeName(runtimes + "/v2026.10.09-000000c/" + launcherPath).constData(), &info), 0);
        QCOMPARE(info.st_mode & (S_ISUID | S_ISGID), 0u);
    }
    // Review F1: tar prints uname/gname unescaped, so a gname shaped like "<size> <date> <time> <name>" shifted
    // the parsed path and hid an absolute member and a write through a symlink from vetMembers.
    void ownerNameSpoofIsRefused() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh-ok", ghAttests); QVERIFY(!gh.isEmpty());
        const QString spoof = "g 1 2026-10-09 14:32 usr/zz";
        QJsonObject absolute = fileMember(root + "/outside/pwn-abs"); absolute.insert("gname", spoof);
        QJsonObject through = fileMember("usr/local/a/pwn-rel"); through.insert("gname", spoof);
        QJsonArray absMembers = runtimeMembers(), chainMembers = runtimeMembers();
        absMembers.append(absolute);
        chainMembers.append(dirMember("usr/local/share")); chainMembers.append(linkMember("usr/local/a", "share")); chainMembers.append(through);
        const QString abs = makeArchive(root, "gnameabs", absMembers), chain = makeArchive(root, "relchain", chainMembers);
        QVERIFY(!abs.isEmpty()); QVERIFY(!chain.isEmpty());
        const QString absError = installAttested(abs, sha256File(abs), runtimes, "v2026.10.09-0000016", gh, "VibeDarling/darling", roomyUnpackedSize);
        QVERIFY2(absError.contains("escapes the runtime folder"), qPrintable(absError));
        const QString chainError = installAttested(chain, sha256File(chain), runtimes, "v2026.10.09-0000018", gh, "VibeDarling/darling", roomyUnpackedSize);
        QVERIFY2(chainError.contains("writes through the symlink usr/local/a"), qPrintable(chainError));
        QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-0000016")); QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-0000018"));
        QVERIFY(vetMembers({"-rw-r--r-- u/" + spoof + " 1 2025-10-09 10:53 /abs"}).contains("unparsable"));
    }
    void cancellationAndBoundedProcessFailures() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes", tag = "v2026.10.09-00000f2";
        const QString archive = makeArchive(root, "good", runtimeMembers()); QVERIFY(!archive.isEmpty());
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        QVERIFY(installAttested(archive, sha256File(archive), runtimes, tag, gh, repository, std::numeric_limits<qint64>::max()).contains("out of range"));
        QCOMPARE(installAttested(archive, sha256File(archive), runtimes, tag, gh, repository, roomyUnpackedSize, [] { return true; }), QString("Cancelled"));
        const auto error = installAttested(archive, sha256File(archive), runtimes, tag, gh, repository, roomyUnpackedSize, [&] { return QFileInfo::exists(runtimes + '/' + tag + ".partial/" + launcherPath); });
        QVERIFY2(error.contains("Cancelled"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(runtimes + '/' + tag)); QVERIFY(!QFileInfo::exists(runtimes + '/' + tag + ".partial"));
        QVERIFY(verifyAttestation(root + "/missing-gh", archive, repository, tag).contains("failed to start"));
        const QString oldGh = writeScript(root + "/old-gh", "echo 'unknown flag: --source-ref' >&2\necho second-line >&2\nexit 1"); QVERIFY(!oldGh.isEmpty());
        const QString oldGhError = verifyAttestation(oldGh, archive, repository, tag);
        QVERIFY2(oldGhError.contains("exited unsuccessfully: unknown flag: --source-ref"), qPrintable(oldGhError)); QVERIFY(!oldGhError.contains("second-line"));
        const QString noisy = writeScript(root + "/noisy", "exec python3 -c 'import sys; sys.stderr.write(\"secret-marker\" * 6000000)' "); QVERIFY(!noisy.isEmpty());
        const QString noisyError = verifyAttestation(noisy, archive, repository, tag);
        QVERIFY2(noisyError.contains("output limit exceeded"), qPrintable(noisyError)); QVERIFY(!noisyError.contains("secret-marker"));
        const QString slow = writeScript(root + "/slow", "exec /usr/bin/sleep 30"); QVERIFY(!slow.isEmpty());
        QElapsedTimer clock; clock.start();
        const QString cancelled = verifyAttestation(slow, archive, repository, tag, [&] { return clock.elapsed() > 250; });
        QVERIFY(cancelled.contains("Cancelled")); QVERIFY(clock.elapsed() < 5000);
        auto nonexec = runtimeMembers(); auto launcher = nonexec.last().toObject(); launcher["mode"] = "644"; nonexec.replace(nonexec.size() - 1, launcher);
        const QString inert = makeArchive(root, "nonexec", nonexec); QVERIFY(!inert.isEmpty());
        QVERIFY(installAttested(inert, sha256File(inert), runtimes, tag, gh, repository, roomyUnpackedSize).contains("executable regular"));
        auto asymmetric = runtimeMembers(); launcher = asymmetric.last().toObject(); launcher["mode"] = "641"; asymmetric.replace(asymmetric.size() - 1, launcher);
        const QString otherExec = makeArchive(root, "otherexec", asymmetric); QVERIFY(!otherExec.isEmpty());
        QVERIFY(installAttested(otherExec, sha256File(otherExec), runtimes, tag, gh, repository, roomyUnpackedSize).contains("executable regular"));
        int visited = 0;
        QStringList listing;
        for (int i = 0; i < 1000; ++i) listing << "-rw-r--r-- 0/0 1 2026-10-09 14:32 usr/local/file" + QString::number(i);
        QCOMPARE(vetMembers(listing, nullptr, [&] { return ++visited == 10; }), QString("Cancelled")); QCOMPARE(visited, 10);
        const QString tree = root + "/tree"; QVERIFY(QDir().mkpath(tree + "/usr/local/bin")); QVERIFY(QDir().mkpath(tree + '/' + runtimeMarker));
        for (int i = 0; i < 100; ++i) { QFile file(tree + "/usr/local/file" + QString::number(i)); QVERIFY(file.open(QIODevice::WriteOnly)); }
        visited = 0;
        QCOMPARE(extractedTreeError(tree, [&] { return ++visited == 10; }), QString("Cancelled")); QCOMPARE(visited, 10);
        const QString large = root + "/large.tar.zst"; { QFile file(large); QVERIFY(file.open(QIODevice::WriteOnly)); QVERIFY(file.resize(8 << 20)); }
        visited = 0;
        QCOMPARE(installAttested(large, QString(64, '0'), runtimes, tag, gh, repository, roomyUnpackedSize, [&] { return ++visited == 4; }), QString("Cancelled")); QCOMPARE(visited, 4);
        const int lockFd = ::open(QFile::encodeName(runtimes + "/.archive.lock").constData(), O_RDWR | O_CLOEXEC); QVERIFY(lockFd >= 0);
        auto unlock = qScopeGuard([&] { ::close(lockFd); }); QCOMPARE(::flock(lockFd, LOCK_EX | LOCK_NB), 0);
        const QString heldCopy = runtimes + "/.archive-Aa12Bb"; QVERIFY(QDir().mkdir(heldCopy));
        { QFile file(heldCopy + "/keep"); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("retained"); }
        clock.restart(); QVERIFY(installAttested(archive, sha256File(archive), runtimes, tag, gh, repository, roomyUnpackedSize).contains("retry the installation")); QVERIFY(clock.elapsed() < 1000);
        QVERIFY(QFileInfo::exists(heldCopy + "/keep")); QVERIFY(!QFileInfo::exists(runtimes + '/' + tag)); QVERIFY(!QFileInfo::exists(runtimes + '/' + tag + ".partial"));
    }
    void fileSizeScanCancellation_data() {
        QTest::addColumn<bool>("periodic");
        QTest::addColumn<qint64>("unpackedSize");
        const qint64 largest = std::numeric_limits<qint64>::max() - LauncherReleases::extractionSlack;
        QTest::newRow("final") << false << roomyUnpackedSize;
        QTest::newRow("final-max-limit") << false << largest;
        QTest::newRow("periodic") << true << roomyUnpackedSize;
        QTest::newRow("periodic-max-limit") << true << largest;
    }
    void fileSizeScanCancellation() {
        using namespace LauncherReleases;
        QFETCH(bool, periodic);
        QFETCH(qint64, unpackedSize);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        const QString root = temporary.path(), runtimes = root + "/runtimes", tag = "v2026.10.09-00000f3";
        qputenv("GH_STUB_SHA7", tag.mid(12, 7).toUtf8());
        const QString archive = makeArchive(root, "good", runtimeMembers()), gh = writeScript(root + "/gh", ghAttests);
        const QString realTar = QStandardPaths::findExecutable("tar"), pidPath = root + "/extract.pid", readyPath = root + "/ready";
        QVERIFY(!archive.isEmpty()); QVERIFY(!gh.isEmpty()); QVERIFY(!realTar.isEmpty()); QVERIFY(QDir().mkpath(root + "/bin"));
        QVERIFY(!writeScript(root + "/bin/tar", "case \"$*\" in\n*-xf*) echo $$ > '" + pidPath + "'\n"
            "  \"" + realTar + "\" \"$@\" || exit $?\n  touch '" + readyPath + "'\n  " + (periodic ? "exec sleep 10" : "exit 0") +
            ";;\n*) exec \"" + realTar + "\" \"$@\";;\nesac").isEmpty());
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", (root + "/bin:").toUtf8() + path);
        int scanCalls = 0;
        const auto outcome = installArchive(archive, sha256File(archive), runtimes, tag, gh, repository, unpackedSize, [&] {
            if (!QFileInfo::exists(readyPath)) return false;
            if (!periodic) {
                QFile pid(pidPath);
                if (!pid.open(QIODevice::ReadOnly) || QFileInfo::exists("/proc/" + QString::fromLatin1(pid.readAll().trimmed()))) return false;
            }
            if (++scanCalls == 1) {
                // Makes the periodic scan due; the next poll cancels first, so this row proves cancellation, not the scan.
                if (periodic) QThread::msleep(2100);
                return false;
            }
            // The completed-extractor row cancels in the final scan; the active row can cancel at a later loop poll.
            return scanCalls == 2;
        });
        QCOMPARE(outcome.status, InstallStatus::Cancelled); QCOMPARE(outcome.error, QString("Cancelled")); QCOMPARE(scanCalls, 2);
        QVERIFY(!QFileInfo::exists(runtimes + '/' + tag)); QVERIFY(!QFileInfo::exists(runtimes + '/' + tag + ".partial"));
    }
    // The cancel result was a string a hostile member name could imitate; the status comes from the callback.
    void installStatusSeparatesCancelFromFailure() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        const QString good = makeArchive(root, "good", runtimeMembers());
        auto bad = runtimeMembers(); bad.append(fileMember("etc/Cancelled"));
        const QString evil = makeArchive(root, "evil", bad); QVERIFY(!good.isEmpty()); QVERIFY(!evil.isEmpty());
        qputenv("GH_STUB_SHA7", "00000a1");
        const auto run = [&](const QString &archive, const QString &tag, Cancelled cancelled) { qputenv("GH_STUB_SHA7", tag.mid(12, 7).toUtf8()); return installArchive(archive, sha256File(archive), runtimes, tag, gh, repository, roomyUnpackedSize, cancelled); };
        const auto failed = run(evil, "v2026.10.09-00000a1", {});
        QVERIFY2(failed.error.contains("Cancelled"), qPrintable(failed.error)); QVERIFY(failed.status == InstallStatus::Failed);
        QVERIFY(run(good, "v2026.10.09-00000a2", [] { return true; }).status == InstallStatus::Cancelled);
        int polls = 0;  // true once, then false: still reported as a cancel
        QVERIFY(run(good, "v2026.10.09-00000a3", [&] { return ++polls == 3; }).status == InstallStatus::Cancelled);
        const auto installed = run(good, "v2026.10.09-00000a4", {});
        QVERIFY(installed.status == InstallStatus::Installed); QVERIFY(installed.error.isEmpty());
        const auto lateCancel = run(good, "v2026.10.09-00000a5", [&] { return QFileInfo::exists(runtimes + "/v2026.10.09-00000a5/" + launcherPath); });
        QVERIFY(lateCancel.status == InstallStatus::Installed);
    }
    // gh and tar stderr reaches the UI, so terminal control characters must not survive.
    void failureMessageDropsControlCharacters() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        const QString archive = makeArchive(root, "good", runtimeMembers()); QVERIFY(!archive.isEmpty());
        const QString gh = writeScript(root + "/gh", "printf 'bad \\033[31mred\\033[0m\\007 flag\\n' >&2\nexit 1"); QVERIFY(!gh.isEmpty());
        const QString error = verifyAttestation(gh, archive, repository, "v2026.10.09-00000d1");
        QVERIFY2(error.contains("bad [31mred[0m flag"), qPrintable(error));
        for (const QChar c : error) QVERIFY2(c.unicode() >= 0x20 && c.unicode() != 0x7f, qPrintable(error.toHtmlEscaped()));
    }
    // The last cancel poll before the rename is the only thing that stops a cancel arriving after the tree walk.
    void cancelAfterTreeWalkStopsBeforeRename() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        const QString good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!good.isEmpty());
        // Polls made once tar has exited are fixed by the tree (regularFileBytes, extractedTreeError, final poll).
        const auto settledPoll = [&](const QString &tag) {
            if (!QFileInfo::exists(runtimes + '/' + tag + ".partial/" + launcherPath)) return false;
            for (const QString &thread : QDir("/proc/self/task").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                QFile children("/proc/self/task/" + thread + "/children");
                if (children.open(QIODevice::ReadOnly) && !children.readAll().trimmed().isEmpty()) return false;
            }
            return true;
        };
        const QString first = "v2026.10.09-00000c1", second = "v2026.10.09-00000c2";
        int settled = 0;
        QCOMPARE(installAttested(good, sha256File(good), runtimes, first, gh, repository, roomyUnpackedSize, [&] { if (settledPoll(first)) ++settled; return false; }), QString());
        // Settled polls: the one that saw tar finish, one per regular file, one per entry, and the final one before the rename.
        qint64 files = 0, entries = 0;
        for (QDirIterator it(runtimes + '/' + first, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories); it.hasNext();) { it.next(); ++entries; files += it.fileInfo().isFile() && !it.fileInfo().isSymLink(); }
        QCOMPARE(qint64(settled), files + entries + 2);
        int polls = 0;
        const QString error = installAttested(good, sha256File(good), runtimes, second, gh, repository, roomyUnpackedSize, [&] { return settledPoll(second) && ++polls == settled; });
        QCOMPARE(error, QString("Cancelled")); QVERIFY(!QFileInfo::exists(runtimes + '/' + second)); QVERIFY(!QFileInfo::exists(runtimes + '/' + second + ".partial"));
    }
    // A killed install leaves <tag>.partial, which blocked the next install of that tag until removed by hand.
    void killedInstallPartialIsReclaimed() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        const QString good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!good.isEmpty());
        const QString tag = "v2026.10.09-00000b1", leftover = runtimes + "/" + tag + ".partial", foreign = runtimes + "/notatag.partial";
        QVERIFY(QDir().mkpath(leftover + "/usr/local")); QVERIFY(QDir().mkpath(foreign));
        QCOMPARE(installAttested(good, sha256File(good), runtimes, tag, gh, repository, roomyUnpackedSize), QString());
        QVERIFY(QFileInfo(runtimes + "/" + tag + "/usr/local/bin/darling").isFile()); QVERIFY(!QFileInfo::exists(leftover));
        QVERIFY(QFileInfo::exists(foreign));
    }
    // Security S5: CI packs only usr/local/**, so anything else in an archive is refused before extraction.
    void membersOutsideUsrLocalAreRefused() {
        using namespace LauncherReleases;
        const QString dir = "drwxr-xr-x 0/0 0 2026-10-09 14:32 ", file = "-rw-r--r-- 0/0 1 2026-10-09 14:32 ";
        QVERIFY(vetMembers({dir + "usr/", dir + "usr/local/", dir + "usr/local/bin/", file + "usr/local/bin/darling", ""}).isEmpty());
        for (const char *path : {"etc/passwd", "usr/lib/libz.so", "usr/localx/file", "./opt/x", "usr/local/../lib/x"}) QVERIFY2(!vetMembers({file + path}).isEmpty(), path);
        for (const char *path : {"etc/passwd", "usr/lib/libz.so", "usr/localx/file", "./opt/x"}) QVERIFY2(vetMembers({file + path}).contains("outside usr/local"), path);
    }
    // Review F2: a symlinked parent of usr/local/bin/darling passed vetting (no member below the link) and
    // the launcher then resolved to a host file, e.g. the setuid /usr/local/bin/darling.
    void foldersAndPathLengthsAreBounded() {
        using namespace LauncherReleases;
        const QString file = "-rw-r--r-- 0/0 1 2026-12-21 01:03 usr/local/";
        const QString longest(maxMemberPathBytes - 10, 'a');
        QCOMPARE(vetMembers({file + longest}), QString());
        QVERIFY(vetMembers({file + longest + "a"}).contains("longer than 1024 bytes"));
        // Few members, but each makes some 500 folders that the listing never names.
        QStringList deep;
        for (int i = 0; i < 401; ++i) deep << file + QString::number(i) + QString("/a").repeated(500);
        QVERIFY(vetMembers(deep).contains("creates more than 200000 files and folders"));
        QCOMPARE(vetMembers(deep.mid(0, 390)), QString());
        QVERIFY(extractInto({}, "/" + QString(PATH_MAX - maxMemberPathBytes, 'a'), 0, {}).contains("too long to extract into"));
    }
    void stagingDeeperThanPathMaxIsRemoved() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), staging = root + "/x.partial";
        QVERIFY(QDir().mkdir(staging) && QDir().mkdir(root + "/outside"));
        QVERIFY(QFile::link(root + "/outside", staging + "/escape"));
        const QByteArray name(200, 'd');
        int fd = ::open(QFile::encodeName(staging).constData(), O_RDONLY | O_DIRECTORY);
        for (int depth = 0; depth < 30; ++depth) {  // over 6000 bytes of path
            QCOMPARE(mkdirat(fd, name.constData(), 0755), 0);
            const int next = openat(fd, name.constData(), O_RDONLY | O_DIRECTORY);
            QVERIFY(next >= 0);
            if (depth == 29) { QCOMPARE(::close(openat(next, "file", O_CREAT | O_WRONLY, 0400)), 0); QCOMPARE(fchmod(next, 0500), 0); }
            ::close(fd); fd = next;
        }
        ::close(fd);
        QFile keep(root + "/outside/keep"); QVERIFY(keep.open(QIODevice::WriteOnly)); keep.close();
        QVERIFY(LauncherReleases::removeStaging(staging));
        QVERIFY(!QFileInfo::exists(staging));
        QVERIFY(keep.exists());
    }
    void tarInheritsNothing() {
        qputenv("TAR_OPTIONS", "--exclude=darling"); qputenv("XZ_OPT", "--bogus");
        const auto environment = LauncherReleases::tarEnvironment();
        qunsetenv("TAR_OPTIONS"); qunsetenv("XZ_OPT");
        QStringList keys = environment.keys(); keys.sort();
        QCOMPARE(keys, QStringList({"LC_ALL", "PATH", "XZ_DEFAULTS"}));
        QCOMPARE(environment.value("XZ_DEFAULTS"), QString("--memlimit-decompress=256MiB"));
    }
    void nightlyMembersAreVetted() {
        using namespace LauncherReleases;
        const auto row = [](const QString &mode, const QString &path) { return mode + " 0/0 1 2026-12-21 01:03 " + path; };
        const auto vet = [](const QList<QStringList> &listings) { return vetArchives(nightlyLayout(), listings); };
        const QString file = "-rwxr-xr-x", dir = "drwxr-xr-x", link = "lrwxrwxrwx", guest = "./opt/darling/libexec/darling/";
        const QStringList top{row(dir, "./"), row(dir, "./opt/"), row(dir, "./opt/darling/")};
        qint64 bytes = 0;
        QCOMPARE(vetArchives(nightlyLayout(), {top + QStringList{row("-rwsr-xr-x", "./opt/darling/bin/darling"), row("-rwxr-sr-x", guest + "usr/bin/write")},
                                               top + QStringList{row("drwxrwxrwt", guest + "private/tmp/"), row("drwxrwxrwt", guest + "private/var/tmp/")}}, &bytes), QString());
        QCOMPARE(bytes, qint64(2));
        QVERIFY(!vetMembers({row(dir, "./")}).isEmpty());  // the release format has no "./" entry
        for (const char *path : {"./etc/passwd", "./opt/other", "./usr/local/x"}) QVERIFY2(vet({{row(file, path)}}).contains("outside opt/darling"), path);
        for (const char *path : {"./opt", "./."}) QVERIFY2(vet({{row(file, path)}}).contains("parent of the runtime folder"), path);
        QVERIFY(vet({{row(file, "./opt/darling/a")}, {row(file, "./opt/darling/a")}}).contains("listed twice"));
        QVERIFY(vet({{row(dir, "./opt/darling/a/")}, {row(file, "./opt/darling/a")}}).contains("listed twice"));
        QVERIFY(vet({{row(file, "./opt/darling/a")}, {row(dir, "./opt/darling/a/")}}).contains("listed twice"));
        const QStringList alias{row(link, "./opt/darling/alias -> bin")}, below{row(file, "./opt/darling/alias/deep/payload")};
        QVERIFY(vet({alias, below}).contains("writes through the symlink"));
        QVERIFY(vet({below, alias}).contains("writes through the symlink"));
        QVERIFY(vet({{row(link, "./opt/darling/bin -> libexec")}}).contains("runtime layout"));
        for (const auto &special : {row("-rwsr-xr-x", "./opt/darling/bin/darlingserver"), row("-rwxr-sr-x", "./opt/darling/bin/darling"),
                                    row("-rwSr--r--", "./opt/darling/a"), row("-rwxr-Sr--", "./opt/darling/a"), row("-rwxr-xr-T", "./opt/darling/a"),
                                    row("-rwsr-sr-x", "./opt/darling/bin/darling"), row("drwxrwxrwt", "./opt/darling/a/")})
            QVERIFY2(vet({{special}}).contains("unexpected setuid"), qPrintable(special));
        const QString inside = "opt/darling/libexec/darling/x";
        for (const char *target : {"/Volumes/SystemRoot/dev", "/System/Library/Frameworks/Kerberos.framework/Kerberos", "/usr/share/zoneinfo", "/proc/self/mounts", "/dev/log", "../../bin/darling"})
            QCOMPARE(nightlySymlinkError(inside, target), QString());
        QCOMPARE(nightlySymlinkError("opt/darling/libexec/darling/Volumes/DarlingEmulatedDrive", "/"), QString());
        for (const char *target : {"/", "/etc/passwd", "/dev/logx", "/dev", "/Volumes/SystemRoot", "/Volumes/SystemRootX/a", "/Volumes/SystemRoot/../home", "/System/Library/Frameworks/../x", "/usr/share/zoneinfo/x", "../../../other", "../../../../etc", "../../../../usr/local"})
            QVERIFY2(!nightlySymlinkError(inside, target).isEmpty(), target);
        QVERIFY(nightlySymlinkError("opt/darling/bin/x", "/dev/log").contains("allow-list"));
        QVERIFY(vet({{row(link, "./opt/darling/x -> /dev/log")}}).contains("allow-list"));
    }
    void nightlyNamesDifferingOnlyByCaseAreRefused() {
        using namespace LauncherReleases;
        const auto row = [](const QString &mode, const QString &path) { return mode + " 0/0 1 2026-12-21 01:03 ./opt/darling/" + path; };
        const QString file = "-rwxr-xr-x";
        QStringList many;
        for (int i = 0; i < 44000; ++i) many << row(file, "lib/File" + QString::number(i));
        QCOMPARE(vetArchives(nightlyLayout(), {many, {row(file, "lib/other")}}), QString());
        const auto refused = [&](const QStringList &first, const QStringList &second) { return vetArchives(nightlyLayout(), {first, second}).contains("differ only by case"); };
        QVERIFY(refused(many, {row(file, "lib/file43999")}));
        QVERIFY(refused(many, {row(file, "LIB/new")}));
        QVERIFY(refused({row("lrwxrwxrwx", "Alias -> bin")}, {row(file, "alias/payload")}));
        QVERIFY(refused({row(file, QString::fromUtf8("\xc3\x89"))}, {row(file, QString::fromUtf8("\xc3\xa9"))}));
        QCOMPARE(vetMembers({"-rw-r--r-- 0/0 1 2026-12-21 01:03 usr/local/A", "-rw-r--r-- 0/0 1 2026-12-21 01:03 usr/local/a"}), QString());
    }
    void nightlyTreeIsVerified() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        const Layout &layout = nightlyLayout();
        QVERIFY(QDir().mkpath(root + "/" + layout.marker) && QDir().mkpath(root + "/opt/darling/bin"));
        QFile launcher(root + "/" + layout.launcher); QVERIFY(launcher.open(QIODevice::WriteOnly)); launcher.close();
        const QByteArray binary = QFile::encodeName(launcher.fileName()), marker = QFile::encodeName(root + "/" + layout.marker);
        QCOMPARE(chmod(binary.constData(), 0755), 0);
        QVERIFY(QFile::link("/Volumes/SystemRoot/dev", root + "/opt/darling/libexec/darling/dev"));
        QCOMPARE(extractedTreeError(root, {}, layout), QString());
        QVERIFY(extractedTreeError(root).contains("outside usr/local"));
        QCOMPARE(chmod(marker.constData(), 01755), 0);
        QVERIFY(extractedTreeError(root, {}, layout).contains("sticky"));
        QCOMPARE(chmod(marker.constData(), 0755), 0);
        QCOMPARE(chmod(binary.constData(), 04755), 0);
        QVERIFY(extractedTreeError(root, {}, layout).contains("setuid"));
        QCOMPARE(chmod(binary.constData(), 0755), 0);
        QVERIFY(QFile::link("/etc/passwd", root + "/opt/darling/libexec/darling/bad"));
        QVERIFY(extractedTreeError(root, {}, layout).contains("allow-list"));
    }
    void symlinkedRuntimeParentsAreRefused() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh-ok", ghAttests); QVERIFY(!gh.isEmpty());
        QVERIFY(makeHostRuntimes(root));
        const struct { const char *name, *tag; QJsonArray members; } cases[] = {
            {"parentlink", "v2026.10.09-0000008", {dirMember("usr"), linkMember("usr/local", root + "/hostlocal")}},
            {"usrlink", "v2026.10.09-0000009", {linkMember("usr", root + "/hostroot")}},
            {"binlink", "v2026.10.09-000000a", {dirMember("usr"), dirMember("usr/local"), linkMember("usr/local/bin", "../../../../hostlocal/bin")}},
            {"etclink", "v2026.10.09-000000b", {dirMember("usr"), dirMember("usr/local"), dirMember("usr/local/bin"), fileMember("usr/local/bin/darling"), dirMember("usr/local/libexec"), linkMember("usr/local/libexec/darling", root + "/hostlocal/libexec/darling")}},
        };
        for (const auto &shape : cases) {
            const QString archive = makeArchive(root, shape.name, shape.members); QVERIFY(!archive.isEmpty());
            const QString error = installAttested(archive, sha256File(archive), runtimes, shape.tag, gh, "VibeDarling/darling", roomyUnpackedSize);
            QVERIFY2(error.contains("runtime layout"), qPrintable(QString(shape.name) + ": " + error));
            QVERIFY2(!QFileInfo::exists(runtimes + "/" + shape.tag), shape.name);
        }
    }
    void symlinkedRuntimeParentsAreNotDiscovered() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const HomeOverride home(temporary.path());
        const QString root = temporary.path(), runtimes = LauncherDiscovery::dataRoot() + "/runtimes";
        QVERIFY(makeHostRuntimes(root));
        QVERIFY(QDir().mkpath(runtimes + "/v2026.10.09-0000008/usr")); QVERIFY(QFile::link(root + "/hostlocal", runtimes + "/v2026.10.09-0000008/usr/local"));
        QVERIFY(QDir().mkpath(runtimes + "/v2026.10.09-0000009")); QVERIFY(QFile::link(root + "/hostroot", runtimes + "/v2026.10.09-0000009/usr"));
        const QString bin = runtimes + "/v2026.10.09-000000a/usr/local"; QVERIFY(QDir().mkpath(bin + "/libexec/darling/private/etc")); QVERIFY(QFile::link(root + "/hostlocal/bin", bin + "/bin"));
        const QString etc = runtimes + "/v2026.10.09-000000b/usr/local"; QVERIFY(QDir().mkpath(etc + "/bin")); QVERIFY(QDir().mkpath(etc + "/libexec"));
        QVERIFY(QFile::copy(root + "/hostlocal/bin/darling", etc + "/bin/darling")); QVERIFY(QFile::link(root + "/hostlocal/libexec/darling", etc + "/libexec/darling"));
        const QString good = runtimes + "/v2026.10.09-000000c/usr/local"; QVERIFY(QDir().mkpath(good + "/bin")); QVERIFY(QDir().mkpath(good + "/libexec/darling/private/etc"));
        QVERIFY(QFile::copy(root + "/hostlocal/bin/darling", good + "/bin/darling"));
        for (const char *tag : {"0000008", "0000009", "000000a", "000000b"}) {
            const QString runtime = runtimes + "/v2026.10.09-" + tag + "/usr/local";
            QVERIFY2(QFileInfo(runtime + "/bin/darling").isExecutable() && QFileInfo(runtime + "/libexec/darling/private/etc").isDir(), tag);
        }
        // QA Gate 2 N1: a hard-linked or setuid launcher has an in-tree canonical path but is still refused.
        const QString linked = runtimes + "/v2026.10.09-000000d/usr/local"; QVERIFY(QDir().mkpath(linked + "/bin")); QVERIFY(QDir().mkpath(linked + "/libexec/darling/private/etc"));
        QCOMPARE(::link(QFile::encodeName(root + "/hostlocal/bin/darling").constData(), QFile::encodeName(linked + "/bin/darling").constData()), 0);
        const QString setuid = runtimes + "/v2026.10.09-000000e/usr/local"; QVERIFY(QDir().mkpath(setuid + "/bin")); QVERIFY(QDir().mkpath(setuid + "/libexec/darling/private/etc"));
        QVERIFY(QFile::copy(root + "/hostlocal/bin/darling", setuid + "/bin/darling")); QCOMPARE(::chmod(QFile::encodeName(setuid + "/bin/darling").constData(), 04700), 0);
        for (const QString &launcher : {linked + "/bin/darling", setuid + "/bin/darling"}) QVERIFY2(QFileInfo(launcher).isExecutable(), qPrintable(launcher));
        // The install lock file and a leftover private archive copy sit beside the runtimes and are never listed.
        { QFile lock(runtimes + "/.archive.lock"); QVERIFY(lock.open(QIODevice::WriteOnly)); }
        const QString stale = runtimes + "/.archive-Ab12Cd/usr/local"; QVERIFY(QDir().mkpath(stale + "/bin")); QVERIFY(QDir().mkpath(stale + "/libexec/darling/private/etc"));
        QVERIFY(QFile::copy(root + "/hostlocal/bin/darling", stale + "/bin/darling"));
        const auto found = LauncherDiscovery::runtimes({}, {});
        QCOMPARE(found.size(), 1); QCOMPARE(found.first().launcher, good + "/bin/darling");
    }
    // Security view property 1: what tar wrote is checked again, so a listing-parser gap cannot reach discovery.
    void extractedTreeIsVerified() {
        using namespace LauncherReleases;
        auto runtime = [](const QString &dir) {
            if (!QDir().mkpath(dir + "/usr/local/bin") || !QDir().mkpath(dir + "/" + runtimeMarker)) return false;
            QFile launcher(dir + "/" + launcherPath); return launcher.open(QIODevice::WriteOnly) && launcher.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        };
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        QVERIFY(runtime(root + "/ok")); QVERIFY(QFile::link("../local/bin/darling", root + "/ok/usr/local/rel-link"));
        QCOMPARE(extractedTreeError(root + "/ok"), QString());
        QVERIFY(runtime(root + "/fifo")); QCOMPARE(::mkfifo(QFile::encodeName(root + "/fifo/usr/local/p").constData(), 0600), 0);
        QVERIFY(extractedTreeError(root + "/fifo").contains("not a file, folder or symlink"));
        QVERIFY(runtime(root + "/hard")); QCOMPARE(::link(QFile::encodeName(root + "/hard/" + launcherPath).constData(), QFile::encodeName(root + "/hard/usr/local/h").constData()), 0);
        QVERIFY(extractedTreeError(root + "/hard").contains("hard link"));
        QVERIFY(runtime(root + "/suid")); QCOMPARE(::chmod(QFile::encodeName(root + "/suid/" + launcherPath).constData(), 04755), 0);
        QVERIFY(extractedTreeError(root + "/suid").contains("setuid"));
        QVERIFY(runtime(root + "/hidden")); QVERIFY(QDir().mkpath(root + "/hidden/usr/local/h/x"));
        QCOMPARE(::mkfifo(QFile::encodeName(root + "/hidden/usr/local/h/x/p").constData(), 0600), 0); QCOMPARE(::chmod(QFile::encodeName(root + "/hidden/usr/local/h").constData(), 0), 0);
        const QString hiddenError = extractedTreeError(root + "/hidden");
        QCOMPARE(::chmod(QFile::encodeName(root + "/hidden/usr/local/h").constData(), 0700), 0);
        QVERIFY(hiddenError.contains("not readable, writable and searchable"));
        for (const char *outside : {"/etc", "/usr/lib"}) {
            const QString dir = root + "/outside" + QString(outside).replace('/', '-'); QVERIFY(runtime(dir)); QVERIFY(QDir().mkpath(dir + outside));
            QVERIFY2(extractedTreeError(dir).contains("outside usr/local"), outside);
        }
        QVERIFY(runtime(root + "/host")); QVERIFY(QDir().mkpath(root + "/split/usr")); QVERIFY(QFile::link(root + "/host/usr/local", root + "/split/usr/local"));
        QVERIFY(extractedTreeError(root + "/split").contains("symlink usr/local has an absolute target"));
        QVERIFY(runtime(root + "/abs")); QVERIFY(QFile::link("/etc", root + "/abs/usr/local/etc"));
        QVERIFY(extractedTreeError(root + "/abs").contains("not on the allow-list"));
        QVERIFY(runtime(root + "/up")); QVERIFY(QFile::link("../../../outside", root + "/up/usr/local/up"));
        QVERIFY(extractedTreeError(root + "/up").contains("points outside usr/local"));
    }
    // Review F4: the signer pin followed the repo argument, so a fork override also replaced the trust root; a repo other than the production one is now refused.
    void signerPinRejectsOtherRepository() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        const QString gh = writeScript(root + "/gh", "echo \"$@\" > '" + root + "/gh-args'; " + ghAttests); QVERIFY(!gh.isEmpty());
        QVERIFY(LauncherReleases::verifyAttestation(gh, root + "/archive.tar.zst", "cristim/darling", "v2026.10.09-3721b65").contains("trusted production repository"));
        QVERIFY(!QFileInfo::exists(root + "/gh-args"));
        qputenv("GH_STUB_SHA7", "3721b65");
        QCOMPARE(LauncherReleases::verifyAttestation(gh, root + "/archive.tar.zst", "VibeDarling/darling", "v2026.10.09-3721b65"), QString());
        QFile args(root + "/gh-args"); QVERIFY(args.open(QIODevice::ReadOnly));
        QCOMPARE(args.readAll().trimmed(), QByteArray("attestation verify " + (root + "/archive.tar.zst").toUtf8() + " --repo VibeDarling/darling --signer-workflow VibeDarling/darling/.github/workflows/release-binaries.yml --source-ref refs/heads/master --deny-self-hosted-runners --format json"));
    }
    // Review F5: two installs of one tag could both pass exists(staging) before either mkpath()ed it; the loser's
    // tar then kept writing into the folder the winner had already renamed into place.
    void concurrentSameTagInstallsAreExclusive() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path();
        const QString gh = writeScript(root + "/gh", ghAttests), archive = makeArchive(root, "good", runtimeMembers()), realTar = QStandardPaths::findExecutable("tar");
        QVERIFY(!gh.isEmpty()); QVERIFY(!archive.isEmpty()); QVERIFY(!realTar.isEmpty()); QVERIFY(QDir().mkpath(root + "/bin"));
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", (root + "/bin:").toUtf8() + path);
        const QString digest = sha256File(archive), tag = "v2026.10.09-0000005";
        int doubleExtractions = 0, wrongWinners = 0, unclearLosers = 0;
        for (int round = 0; round < 20; ++round) {
            const QString work = root + "/round" + QString::number(round), runtimes = work + "/runtimes";
            QVERIFY(QDir().mkpath(work + "/barrier"));
            // Listings wait for each other so both installs reach the staging claim together; extractions are counted and
            // slowed. The round's folder is written into the script because tar inherits no environment.
            QVERIFY(!writeScript(root + "/bin/tar", "barrier='" + work + "/barrier'\ncase \"$*\" in\n"
                "*-tvf*) \"" + realTar + "\" \"$@\" || exit $?; : > \"$barrier/$$\"; i=0\n"
                "  while [ $i -lt 500 ]; do set -- \"$barrier\"/*; [ $# -ge 2 ] && exit 0; i=$((i+1)); sleep 0.01; done; exit 0;;\n"
                "*-xf*) echo x >> \"$barrier/../extracts\"; sleep 0.3;;\nesac\nexec \"" + realTar + "\" \"$@\"").isEmpty());
            QString first, second;
            QThread *a = QThread::create([&] { first = installAttested(archive, digest, runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize); });
            QThread *b = QThread::create([&] { second = installAttested(archive, digest, runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize); });
            a->start(); b->start(); const bool finished = a->wait(60000) && b->wait(60000); a->wait(); b->wait(); delete a; delete b; QVERIFY(finished);
            QFile log(work + "/extracts"); QVERIFY(log.open(QIODevice::ReadOnly));
            if (log.readAll().count('x') != 1) ++doubleExtractions;
            if (first.isEmpty() == second.isEmpty()) ++wrongWinners;
            const QString loser = first.isEmpty() ? second : first;
            if (!loser.contains("another install of " + tag)) { ++unclearLosers; qInfo() << "round" << round << "loser:" << loser; }
            QVERIFY(QFileInfo(runtimes + "/" + tag + "/" + launcherPath).isFile()); QVERIFY(!QFileInfo::exists(runtimes + "/" + tag + ".partial"));
        }
        qInfo() << "rounds with two extractions:" << doubleExtractions << "without exactly one winner:" << wrongWinners << "loser not told about the other install:" << unclearLosers;
        QCOMPARE(doubleExtractions, 0); QCOMPARE(wrongWinners, 0); QCOMPARE(unclearLosers, 0);
    }
    // Review F6: every failure after staging was created left <tag>.partial behind and blocked all retries.
    void failedInstallCleansUpOnlyItsOwnStaging() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        QJsonArray brokenMembers = runtimeMembers(); brokenMembers.removeLast();
        const QString broken = makeArchive(root, "nolauncher", brokenMembers), good = makeArchive(root, "good", runtimeMembers());
        QVERIFY(!broken.isEmpty()); QVERIFY(!good.isEmpty());
        const QString tag = "v2026.10.09-0000006";
        const QString error = installAttested(broken, sha256File(broken), runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize);
        QVERIFY2(error.contains("bin/darling"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(runtimes + "/" + tag + ".partial"));
        QCOMPARE(installAttested(good, sha256File(good), runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize), QString());
        const QString foreign = runtimes + "/v2026.10.09-0000007.partial"; QVERIFY(QDir().mkpath(foreign));
        { QFile mine(foreign + "/someone-elses"); QVERIFY(mine.open(QIODevice::WriteOnly)); }
        // A live install holds .archive.lock shared; its staging folder must survive.
        const int liveFd = ::open(QFile::encodeName(runtimes + "/.archive.lock").constData(), O_RDWR | O_CLOEXEC); QVERIFY(liveFd >= 0);
        auto release = qScopeGuard([&] { ::close(liveFd); }); QCOMPARE(::flock(liveFd, LOCK_SH), 0);
        QVERIFY(installAttested(good, sha256File(good), runtimes, "v2026.10.09-0000007", gh, "VibeDarling/darling", roomyUnpackedSize).contains("another install"));
        QVERIFY(QFileInfo::exists(foreign + "/someone-elses"));
        release.dismiss(); ::close(liveFd);
        // No launcher, so the install fails after tar has applied the read-only folder mode.
        QJsonArray lockedMembers = runtimeMembers(); lockedMembers.removeLast(); QJsonObject locked = dirMember("usr/local/locked"); locked.insert("mode", "555");
        lockedMembers.append(locked); lockedMembers.append(fileMember("usr/local/locked/file"));
        const QString readOnly = makeArchive(root, "readonly", lockedMembers); QVERIFY(!readOnly.isEmpty());
        const QString lockedError = installAttested(readOnly, sha256File(readOnly), runtimes, "v2026.10.09-000000d", gh, "VibeDarling/darling", roomyUnpackedSize);
        QVERIFY2(!lockedError.isEmpty() && !lockedError.contains("remove it by hand"), qPrintable(lockedError));
        QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-000000d.partial"));
    }
    // Security P2: symlinks to absolute targets are refused unless they are one of the released image's own pairs,
    // and relative ones may not leave usr/local.
    void symlinkTargetsAreConfined() {
        using namespace LauncherReleases;
        const QString kerberos = "/System/Library/Frameworks/Kerberos.framework/Kerberos", libkrb5 = "usr/local/libexec/darling/usr/lib/libkrb5.dylib";
        QCOMPARE(symlinkTargetError(libkrb5, kerberos), QString());
        QCOMPARE(symlinkTargetError("usr/local/libexec/darling/usr/bin/ruby", "/System/Library/Frameworks/Ruby.framework/Versions/2.6/usr/bin/ruby"), QString());
        QVERIFY(symlinkTargetError(libkrb5, "/etc/passwd").contains("not on the allow-list"));
        QVERIFY(symlinkTargetError("usr/local/libexec/darling/usr/lib/other.dylib", kerberos).contains("not on the allow-list"));
        QVERIFY(symlinkTargetError("usr/local/libexec/darling/private/etc/passwd", "/etc/passwd").contains("not on the allow-list"));
        for (const char *target : {"darling", "../bin/darling", "../../local/lib", "../lib/x"}) QVERIFY2(symlinkTargetError("usr/local/bin/x", target).isEmpty(), target);
        for (const char *target : {"../..", "../../../..", "../../../etc", "../../../../outside"}) QVERIFY2(symlinkTargetError("usr/local/bin/x", target).contains("outside usr/local"), target);
        for (const char *target : {"a/../../../..", "./x", "a//b", "a/", "", "a/.", "a\\b"}) QVERIFY2(symlinkTargetError("usr/local/bin/x", target).contains("unsupported target"), target);
        const QString line = "lrwxrwxrwx 0/0 0 2026-10-09 14:32 ";
        QVERIFY(vetMembers({line + libkrb5 + " -> " + kerberos}).isEmpty());
        QVERIFY(vetMembers({line + "usr/local/etc -> /etc"}).contains("not on the allow-list"));
        QVERIFY(vetMembers({line + "usr/local/up -> ../../../tmp"}).contains("outside usr/local"));
    }
    // Security P2: the archive was opened four times (hash, gh, list, extract), so swapping the file after hashing
    // installed bytes that were never verified. Only a private copy is read after hashing now.
    void archiveSwappedAfterHashingIsNotInstalled() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        QJsonArray goodMembers = runtimeMembers(), evilMembers = runtimeMembers();
        QJsonObject evilLauncher = evilMembers.last().toObject(); evilLauncher.insert("data", "evil"); evilMembers.replace(evilMembers.size() - 1, evilLauncher);
        const QString good = makeArchive(root, "good", goodMembers), evil = makeArchive(root, "evil", evilMembers);
        QVERIFY(!good.isEmpty()); QVERIFY(!evil.isEmpty());
        const QString download = root + "/download.tar.zst"; QVERIFY(QFile::copy(good, download));
        // The "attacker" replaces the downloaded file while the attestation check runs.
        const QString gh = writeScript(root + "/gh", "cp '" + evil + "' '" + download + "'; " + ghAttests); QVERIFY(!gh.isEmpty());
        QCOMPARE(installAttested(download, sha256File(good), runtimes, "v2026.10.09-000000e", gh, "VibeDarling/darling", roomyUnpackedSize), QString());
        QFile launcher(runtimes + "/v2026.10.09-000000e/" + launcherPath); QVERIFY(launcher.open(QIODevice::ReadOnly)); QCOMPARE(launcher.readAll(), QByteArray("x"));
        QCOMPARE(sha256File(download), sha256File(evil));
        QCOMPARE(QDir(runtimes).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).filter(QRegularExpression("^(?!\\.archive\\.lock$)")), QStringList{"v2026.10.09-000000e"});
        QCOMPARE(::mkfifo(QFile::encodeName(root + "/fifo.tar.zst").constData(), 0600), 0);
        QVERIFY(installAttested(root + "/fifo.tar.zst", sha256File(good), runtimes, "v2026.10.09-000000f", gh, "VibeDarling/darling", roomyUnpackedSize).contains("not a regular file"));
        QVERIFY(QFile::link(good, root + "/link.tar.zst"));
        QVERIFY(installAttested(root + "/link.tar.zst", sha256File(good), runtimes, "v2026.10.09-000000f", gh, "VibeDarling/darling", roomyUnpackedSize).contains("it is a symlink"));
    }
    // Security P2: unpacked_size was never enforced, so a zstd zero bomb unpacked without bound.
    void unpackedSizeIsEnforced() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        QJsonArray bombMembers = runtimeMembers(); bombMembers.append(QJsonObject{{"name", "usr/local/zeros"}, {"zeros", 8 << 20}});
        const QString bomb = makeArchive(root, "bomb", bombMembers); QVERIFY(!bomb.isEmpty()); QVERIFY(QFileInfo(bomb).size() < 64 << 10);
        const QString error = installAttested(bomb, sha256File(bomb), runtimes, "v2026.10.09-0000010", gh, "VibeDarling/darling", 4096);
        QVERIFY2(error.contains("more than the 4096 in manifest.json"), qPrintable(error));
        QCOMPARE(QDir(runtimes).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).filter(QRegularExpression("^(?!\\.archive\\.lock$)")), QStringList());
        QCOMPARE(installAttested(bomb, sha256File(bomb), runtimes, "v2026.10.09-0000011", gh, "VibeDarling/darling", (8 << 20) + 1), QString());
        QVERIFY(installAttested(bomb, sha256File(bomb), runtimes, "v2026.10.09-0000012", gh, "VibeDarling/darling", 0).contains("no unpacked size"));
        // A tar that writes more than its listing promised is stopped while it runs.
        const QString realTar = QStandardPaths::findExecutable("tar"); QVERIFY(!realTar.isEmpty()); QVERIFY(QDir().mkpath(root + "/bin"));
        QVERIFY(!writeScript(root + "/bin/tar", "case \"$*\" in\n*-xf*) \"" + realTar + "\" \"$@\" || exit $?; prev=; for a; do [ \"$prev\" = -C ] && dir=$a; prev=$a; done\n"
            "  head -c 4194304 /dev/zero > \"$dir/usr/local/extra\"; sleep 10;;\n*) exec \"" + realTar + "\" \"$@\";;\nesac").isEmpty());
        const QByteArray path = qgetenv("PATH");
        struct Restore { QByteArray path; ~Restore() { qputenv("PATH", path); } } restore{path};
        qputenv("PATH", (root + "/bin:").toUtf8() + path);
        const QString good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!good.isEmpty());
        QElapsedTimer clock; clock.start();
        const QString overrun = installAttested(good, sha256File(good), runtimes, "v2026.10.09-0000013", gh, "VibeDarling/darling", 1);
        QVERIFY2(overrun.contains("extraction wrote more than"), qPrintable(overrun)); QVERIFY2(clock.elapsed() < 8000, qPrintable(QString::number(clock.elapsed())));
        QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-0000013")); QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-0000013.partial"));
    }
    // Security P2 harness cases unamespace and abslink_write, plus the review's gnameabs and an absolute relchain:
    // every one is refused and nothing appears anywhere outside the runtimes folder.
    void hostileArchivesWriteNothingOutside() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes", canary = root + "/canary";
        QVERIFY(QDir().mkpath(canary));
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        QJsonObject unamespace = fileMember("../../../" + canary.mid(1) + "/unamespace"); unamespace.insert("uname", "u 0/0 0 2026-01-01 00:00 usr/local/ok");
        QJsonObject gnameabs = fileMember(canary + "/gnameabs"); gnameabs.insert("gname", "x 0 2026-01-01 00:00 usr/local/fake"); gnameabs.insert("uname", "a b");
        // Python's tarfile keeps the first 32 bytes of uname/gname, which still holds the spoof shape.
        const struct { const char *name; QJsonArray extra; const char *reason; } cases[] = {
            {"unamespace", {unamespace}, "escapes the runtime folder"},
            {"abslink_write", {linkMember("usr/local/lnk", canary), fileMember("usr/local/lnk/abslink_write")}, "not on the allow-list"},
            {"gnameabs", {gnameabs}, "escapes the runtime folder"},
            {"relchain", {linkMember("usr/local/y", "../../../../../../../../../" + canary.mid(1)), linkMember("usr/local/x", "y"), fileMember("usr/local/x/relchain")}, "points outside usr/local"},
        };
        auto outside = [&] {
            QStringList paths;
            QDirIterator entries(root, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (entries.hasNext()) { const QString path = entries.next(); if (path != runtimes && !path.startsWith(runtimes + "/")) paths << path; }
            paths.sort(); return paths;
        };
        int index = 0;
        for (const auto &shape : cases) {
            QJsonArray members = runtimeMembers(); for (const auto &member : shape.extra) members.append(member);
            const QString archive = makeArchive(root, shape.name, members); QVERIFY(!archive.isEmpty());
            const QStringList before = outside();
            const QString tag = "v2026.10.09-00000a" + QString::number(index++);
            const QString error = installAttested(archive, sha256File(archive), runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize);
            QVERIFY2(error.contains(shape.reason), qPrintable(QString(shape.name) + ": " + error));
            QCOMPARE(outside(), before);
            QVERIFY2(!QFileInfo::exists(runtimes + "/" + tag) && !QFileInfo::exists(runtimes + "/" + tag + ".partial"), shape.name);
        }
        QVERIFY(QDir(canary).isEmpty());
    }
    // QA Gate 2 N2: deletion probes showed no test depended on these installArchive checks.
    void installArchiveRunsEveryPostExtractionCheck() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        auto install = [&](const QString &archive, const QString &tag) { return installAttested(archive, sha256File(archive), runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize); };
        // Caught only by extractedTreeError, so it fails if installArchive stops calling it.
        QJsonArray hidden = runtimeMembers(); QJsonObject locked = dirMember("usr/local/locked"); locked.insert("mode", "0");
        hidden.append(locked); hidden.append(fileMember("usr/local/locked/x"));
        const QString hiddenArchive = makeArchive(root, "hidden", hidden); QVERIFY(!hiddenArchive.isEmpty());
        const QString hiddenError = install(hiddenArchive, "v2026.10.09-00000b1");
        QVERIFY2(hiddenError.contains("not readable, writable and searchable"), qPrintable(hiddenError));
        // A folder at the launcher path passes every canonical-path check and is caught only by the regular-file check.
        QJsonArray folder = runtimeMembers(); folder.removeLast(); folder.append(dirMember("usr/local/bin/darling"));
        const QString folderArchive = makeArchive(root, "folder", folder); QVERIFY(!folderArchive.isEmpty());
        const QString folderError = install(folderArchive, "v2026.10.09-00000b2");
        QVERIFY2(folderError.contains("is not a regular file"), qPrintable(folderError));
        // The target appears after the early check but before the claim (a tar wrapper makes it during the listing).
        const QString realTar = QStandardPaths::findExecutable("tar"); QVERIFY(!realTar.isEmpty()); QVERIFY(QDir().mkpath(root + "/bin"));
        QVERIFY(!writeScript(root + "/bin/tar", "case \"$*\" in\n*-tvf*) mkdir -p '" + runtimes + "/v2026.10.09-00000b3';;\nesac\nexec \"" + realTar + "\" \"$@\"").isEmpty());
        const QByteArray path = qgetenv("PATH");
        struct Restore { QByteArray path; ~Restore() { qputenv("PATH", path); } } restore{path};
        qputenv("PATH", (root + "/bin:").toUtf8() + path);
        const QString good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!good.isEmpty());
        const QString raceError = install(good, "v2026.10.09-00000b3");
        QVERIFY2(raceError.contains("already exists"), qPrintable(raceError));
        QVERIFY(!QFileInfo::exists(runtimes + "/v2026.10.09-00000b3.partial")); QVERIFY(QDir(runtimes + "/v2026.10.09-00000b3").isEmpty());
        for (const char *tag : {"v2026.10.09-00000b1", "v2026.10.09-00000b2"})
            QVERIFY2(!QFileInfo::exists(runtimes + "/" + tag) && !QFileInfo::exists(runtimes + "/" + tag + ".partial"), tag);
    }
    // QA Gate 2 N5: under a UTF-8 locale tar printed non-ASCII names raw and they installed; under C they were
    // escaped and refused. The listing now always runs under C.
    void vettingDoesNotDependOnLocale() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        QJsonArray members = runtimeMembers(); members.append(fileMember(QString::fromUtf8("usr/local/caf\xc3\xa9")));
        const QString archive = makeArchive(root, "utf8", members); QVERIFY(!archive.isEmpty());
        const QByteArray previous = qgetenv("LC_ALL");
        struct Restore { QByteArray value; ~Restore() { if (value.isNull()) qunsetenv("LC_ALL"); else qputenv("LC_ALL", value); } } restore{previous};
        qputenv("LC_ALL", "C.UTF-8");
        const QString error = installAttested(archive, sha256File(archive), runtimes, "v2026.10.09-00000c1", gh, "VibeDarling/darling", roomyUnpackedSize);
        QVERIFY2(error.contains("needs escaping"), qPrintable(error));
    }
    // QA Gate 2 N6: the write-through check compared every member with every earlier symlink (60k members with
    // 10k links took 47 s). It is now linear.
    void vettingLargeListingsIsFast() {
        using namespace LauncherReleases;
        QStringList listing;
        for (int i = 0; i < 10000; ++i) listing << "lrwxrwxrwx 0/0 0 2026-10-09 14:32 usr/local/l" + QString::number(i) + " -> bin";
        for (int i = 0; i < 50000; ++i) listing << "-rw-r--r-- 0/0 1 2026-10-09 14:32 usr/local/d" + QString::number(i % 100) + "/f" + QString::number(i);
        listing << "-rw-r--r-- 0/0 1 2026-10-09 14:32 usr/local/l9999/through";
        QElapsedTimer clock; clock.start();
        QVERIFY(vetMembers(listing).contains("writes through the symlink usr/local/l9999: usr/local/l9999/through"));
        QVERIFY2(clock.elapsed() < 5000, qPrintable(QString::number(clock.elapsed()) + " ms"));
    }
    // Security re-check: devices were refused only because their "1,3" size column did not parse; the device
    // check itself was unreachable for them.
    void deviceMembersAreRefusedAsDevices() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests); QVERIFY(!gh.isEmpty());
        int index = 0;
        for (const char *type : {"chr", "blk", "fifo"}) {
            QJsonArray members = runtimeMembers(); members.append(QJsonObject{{"name", "usr/local/dev"}, {"type", type}});
            const QString archive = makeArchive(root, type, members); QVERIFY(!archive.isEmpty());
            const QString tag = "v2026.10.09-00000d" + QString::number(index++);
            const QString error = installAttested(archive, sha256File(archive), runtimes, tag, gh, "VibeDarling/darling", roomyUnpackedSize);
            QVERIFY2(error.contains("hard link or device member: usr/local/dev"), qPrintable(QString(type) + ": " + error));
            QVERIFY(!QFileInfo::exists(runtimes + "/" + tag)); QVERIFY(!QFileInfo::exists(runtimes + "/" + tag + ".partial"));
        }
        for (const char *line : {"crw-r--r-- 0/0 1,3 2026-10-09 14:32 usr/local/c", "brw-r--r-- 0/0 8, 0 2026-10-09 14:32 usr/local/b"})
            QVERIFY2(vetMembers({line}).contains("hard link or device member"), line);
    }
    // Security re-check item 2: nothing bounded how many members an archive could have.
    void memberCountIsCapped() {
        using namespace LauncherReleases;
        QStringList listing{"drwxr-xr-x 0/0 0 2026-10-09 14:32 usr/local/d"};
        // usr, usr/local and usr/local/d count too: they are created as well.
        for (qint64 i = 3; i < maxArchiveMembers; ++i) listing << "-rw-r--r-- 0/0 0 2026-10-09 14:32 usr/local/d/" + QString::number(i);
        QCOMPARE(vetMembers(listing), QString());
        listing << "-rw-r--r-- 0/0 0 2026-10-09 14:32 usr/local/d/one-more";
        QVERIFY(vetMembers(listing).contains("creates more than 200000 files and folders"));
        QVERIFY(vetMembers(QStringList(maxArchiveMembers + 1, listing.first())).contains("more than 200000 members"));
    }
    // QA delta D1: a killed install left its .archive-XXXXXX copy (about the archive's size) behind for good.
    void staleArchiveCopiesAreRemovedOnlyWhenNoInstallRuns() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString gh = writeScript(root + "/gh", ghAttests), good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!gh.isEmpty()); QVERIFY(!good.isEmpty());
        QVERIFY(QDir().mkpath(runtimes + "/.archive-Ab12Cd")); { QFile copy(runtimes + "/.archive-Ab12Cd/runtime.tar.zst"); QVERIFY(copy.open(QIODevice::WriteOnly)); }
        QVERIFY(QDir().mkpath(root + "/outside")); { QFile keep(root + "/outside/keep"); QVERIFY(keep.open(QIODevice::WriteOnly)); }
        QVERIFY(QFile::link(root + "/outside", runtimes + "/.archive-Zz99Zz"));
        QVERIFY(QDir().mkpath(runtimes + "/.archive-other")); // does not match the six-character pattern
        // Another install holds the lock shared: nothing may be removed.
        const int other = ::open(QFile::encodeName(runtimes + "/.archive.lock").constData(), O_RDWR | O_CREAT, 0600); QVERIFY(other >= 0);
        QCOMPARE(flock(other, LOCK_SH), 0);
        QCOMPARE(installAttested(good, sha256File(good), runtimes, "v2026.10.09-00000e1", gh, "VibeDarling/darling", roomyUnpackedSize), QString());
        QVERIFY(QFileInfo::exists(runtimes + "/.archive-Ab12Cd/runtime.tar.zst"));
        ::close(other);
        QCOMPARE(installAttested(good, sha256File(good), runtimes, "v2026.10.09-00000e2", gh, "VibeDarling/darling", roomyUnpackedSize), QString());
        QVERIFY(!QFileInfo::exists(runtimes + "/.archive-Ab12Cd"));
        QVERIFY(QFileInfo(runtimes + "/.archive-Zz99Zz").isSymLink()); QVERIFY(QFileInfo::exists(root + "/outside/keep"));
        QVERIFY(QFileInfo::exists(runtimes + "/.archive-other"));
    }
    // QA delta D4: attestation must check the private copy that is listed and extracted, not the original path.
    void attestationChecksThePrivateCopy() {
        using namespace LauncherReleases;
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const QString root = temporary.path(), runtimes = root + "/runtimes";
        const QString good = makeArchive(root, "good", runtimeMembers()); QVERIFY(!good.isEmpty());
        // The stub records the path it was asked to verify and the hash of that file at that moment.
        const QString gh = writeScript(root + "/gh", "echo \"$3\" > '" + root + "/gh-path'; sha256sum \"$3\" | cut -d' ' -f1 > '" + root + "/gh-hash'; " + ghAttests); QVERIFY(!gh.isEmpty());
        QCOMPARE(installAttested(good, sha256File(good), runtimes, "v2026.10.09-00000f1", gh, "VibeDarling/darling", roomyUnpackedSize), QString());
        QFile pathFile(root + "/gh-path"), hashFile(root + "/gh-hash"); QVERIFY(pathFile.open(QIODevice::ReadOnly)); QVERIFY(hashFile.open(QIODevice::ReadOnly));
        const QString verified = QString::fromUtf8(pathFile.readAll()).trimmed();
        QVERIFY2(verified.startsWith(runtimes + "/.archive-") && verified.endsWith("/runtime.tar.zst"), qPrintable(verified));
        QCOMPARE(QString::fromUtf8(hashFile.readAll()).trimmed(), sha256File(good));
        QVERIFY(!QFileInfo::exists(verified));
    }
    // An older, genuinely attested master build republished under a new tag must not install.
    void attestationMustMatchTheTagCommit() {
        using namespace LauncherReleases;
        const auto output = [](const char *digest) { return QByteArray("[{\"verificationResult\":{\"signature\":{\"certificate\":{\"sourceRepositoryDigest\":\"") + digest + "\"}}}}]"; };
        const QString tag = "v2026.10.09-3721b65";
        QVERIFY(attestedSourceError(output("3721b65aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), tag).isEmpty());
        QVERIFY(attestedSourceError(output("0000000aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), tag).contains("not the commit 3721b65"));
        QVERIFY(attestedSourceError(output(""), tag).contains("not the commit"));
        QVERIFY(attestedSourceError("", tag).contains("no attestation"));
        QVERIFY(attestedSourceError("[]", tag).contains("no attestation"));
        QVERIFY(attestedSourceError("not json", tag).contains("no attestation"));
        QVERIFY(attestedSourceError(output("3721b65aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), "latest").contains("not a release tag"));
    }
    void releaseTagsAndSelection() {
        using namespace LauncherReleases;
        for (const char *good : {"v2026.10.09-3721b65", "v2026.10.09-3721b65-r2"}) QVERIFY2(validTag(good), good);
        for (const char *bad : {"2026-10-09-14-32-3721b65", "v2026.10.09-3721b6", "v2026.10.09-3721b65.partial", "v2026.10.09-XYZ1234", "latest", "../v2026.10.09-3721b65", "v2026.10.09-3721b65\n", "v2026.10.09-3721b65-r2\n"}) QVERIFY2(!validTag(bad), bad);
        QVERIFY(!hostArchitecture().isEmpty());
        const QString tag = "v2026.10.09-3721b65", file = "darling-runtime-" + tag + "-linux-aarch64.tar.zst", url = "https://github.com/VibeDarling/darling/releases/download/" + tag + "/" + file;
        const QJsonObject entry{{"file", file}, {"url", url}, {"sha256", QString(64, 'a')}, {"size", 1}, {"unpacked_size", 2}, {"install_root", "usr/local"}, {"launcher", "usr/local/bin/darling"}};
        const QJsonObject manifest{{"schema", 1}, {"version", tag}, {"artifacts", QJsonObject{{"aarch64", entry}}}};
        const QJsonObject release{{"tag_name", tag}, {"assets", QJsonArray{QJsonObject{{"name", file}, {"browser_download_url", url}, {"digest", "sha256:" + QString(64, 'a')}}}}};
        auto chosen = select(release, manifest, "aarch64", false); QVERIFY2(chosen.valid(), qPrintable(chosen.error));
        QCOMPARE(chosen.tag, tag); QCOMPARE(chosen.artifact.sha256, QString(64, 'a')); QCOMPARE(chosen.artifact.url, url);
        auto with = [](QJsonObject object, const QString &key, const QJsonValue &value) { object.insert(key, value); return object; };
        auto entryWith = [&](const QString &key, const QJsonValue &value) { return with(manifest, "artifacts", QJsonObject{{"aarch64", with(entry, key, value)}}); };
        QVERIFY(select(release, manifest, "x86_64", false).error.contains("no runtime for x86_64"));
        QVERIFY(select(with(release, "prerelease", true), manifest, "aarch64", false).error.contains("prerelease"));
        QVERIFY(select(with(release, "prerelease", true), manifest, "aarch64", true).valid());
        QVERIFY(select(release, with(manifest, "prerelease", true), "aarch64", false).error.contains("prerelease"));
        QVERIFY(select(release, with(manifest, "prerelease", true), "aarch64", true).valid());
        QVERIFY(select(with(release, "draft", true), manifest, "aarch64", true).error.contains("draft"));
        QVERIFY(select(release, with(manifest, "schema", 2), "aarch64", false).error.contains("schema"));
        QVERIFY(select(release, with(manifest, "version", "v2026.10.08-aaaaaaa"), "aarch64", false).error.contains("does not match"));
        QVERIFY(select(release, entryWith("install_root", "opt"), "aarch64", false).error.contains("install_root"));
        QVERIFY(select(release, entryWith("launcher", "usr/local/bin/other"), "aarch64", false).error.contains("install_root"));
        QVERIFY(select(release, entryWith("file", "other.tar.zst"), "aarch64", false).error.contains("file name"));
        QVERIFY(select(release, entryWith("sha256", "bb"), "aarch64", false).error.contains("SHA-256"));
        QVERIFY(select(release, entryWith("sha256", QString(64, 'b')), "aarch64", false).error.contains("differs from the GitHub digest"));
        QVERIFY(select(release, entryWith("url", "https://github.com/evil/darling/releases/download/x"), "aarch64", false).error.contains("url differs"));
        QVERIFY(select(with(release, "assets", QJsonArray{}), manifest, "aarch64", false).error.contains("does not list"));
        QVERIFY(select(with(release, "tag_name", "2026-10-09-14-32-3721b65"), manifest, "aarch64", false).error.contains("not vYYYY"));
    }
    // Review F7: select() accepted a size of 0 or below and any URL scheme or host, as long as manifest and release agreed.
    void selectionRequiresSizeAndGitHubHttpsUrl() {
        using namespace LauncherReleases;
        const QString tag = "v2026.10.09-3721b65", file = "darling-runtime-" + tag + "-linux-aarch64.tar.zst";
        auto choose = [&](const QString &url, const QJsonValue &size) {
            const QJsonObject entry{{"file", file}, {"url", url}, {"sha256", QString(64, 'a')}, {"size", size}, {"unpacked_size", 2}, {"install_root", "usr/local"}, {"launcher", "usr/local/bin/darling"}};
            const QJsonObject manifest{{"schema", 1}, {"version", tag}, {"artifacts", QJsonObject{{"aarch64", entry}}}};
            const QJsonObject release{{"tag_name", tag}, {"assets", QJsonArray{QJsonObject{{"name", file}, {"browser_download_url", url}}}}};
            return select(release, manifest, "aarch64", false);
        };
        const QString good = "https://github.com/VibeDarling/darling/releases/download/" + tag + "/" + file;
        QVERIFY(choose(good, 1).valid()); QVERIFY(choose("https://objects.githubusercontent.com/x/" + file, 1).valid());
        for (const QJsonValue &size : {QJsonValue(0), QJsonValue(-1), QJsonValue("5"), QJsonValue()}) QVERIFY(choose(good, size).error.contains("no size"));
        for (const char *url : {"http://github.com/VibeDarling/darling/releases/download/x", "https://evil.invalid/x", "https://github.com.evil.invalid/x",
                                "https://github.com:8443/x", "https://user@github.com/x", "file:///etc/passwd", "ftp://github.com/x"})
            QVERIFY2(choose(url, 1).error.contains("not an https download from GitHub"), url);
    }
    void prebuiltRuntimesAreDiscoveredByTag() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); const HomeOverride home(temporary.path());
        const QString tag = LauncherDiscovery::dataRoot() + "/runtimes/v2026.10.09-3721b65";
        QVERIFY(QDir().mkpath(tag + "/usr/local/bin")); QVERIFY(QDir().mkpath(tag + "/usr/local/libexec/darling/private/etc"));
        QFile launcher(tag + "/usr/local/bin/darling"); QVERIFY(launcher.open(QIODevice::WriteOnly)); launcher.close(); QVERIFY(launcher.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto found = LauncherDiscovery::runtimes({}, {}); QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().launcher, launcher.fileName()); QCOMPARE(found.first().installRoot, tag + "/usr/local");
        const QString partial = tag + ".partial"; QVERIFY(QDir().mkpath(partial + "/usr/local/bin")); QVERIFY(QDir().mkpath(partial + "/usr/local/libexec/darling/private/etc"));
        QVERIFY(QFile::copy(launcher.fileName(), partial + "/usr/local/bin/darling")); QCOMPARE(LauncherDiscovery::runtimes({}, {}).size(), 1);
        QVERIFY(QFile::remove(launcher.fileName())); QVERIFY(QFile::link("/bin/true", launcher.fileName())); QVERIFY(LauncherDiscovery::runtimes({}, {}).isEmpty());
    }
    void runtimeDefaults() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString root = temporary.path(), install = root + "/installed";
        QVERIFY(QDir().mkpath(install + "/bin"));
        QFile launcher(install + "/bin/darling"); QVERIFY(launcher.open(QIODevice::WriteOnly)); launcher.close();
        QVERIFY(launcher.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QVERIFY(LauncherDiscovery::runtimes({root}, launcher.fileName()).isEmpty());
        QVERIFY(QDir().mkpath(install + "/libexec/darling/private/etc"));
        auto found = LauncherDiscovery::runtimes({root}, launcher.fileName()); QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().launcher, launcher.fileName()); QCOMPARE(found.first().installRoot, install);
        QString built = root + "/darling-workspace";
        QVERIFY(QDir().mkpath(built + "/build/src/startup"));
        QVERIFY(QDir().mkpath(built + "/image/usr/local/libexec/darling/private/etc"));
        QVERIFY(QFile::copy(launcher.fileName(), built + "/build/src/startup/darling"));
        QCOMPARE(LauncherDiscovery::runtimes({root}, launcher.fileName()).size(), 2);
        QCOMPARE(LauncherDiscovery::managedPrefix(root), root + "/prefixes/default");
        QVERIFY(QDir().mkpath(built + "/build"));
        QVERIFY(QFile::copy(launcher.fileName(), built + "/build/launcher-fixture-helper"));
        QCOMPARE(LauncherDiscovery::helperExecutable({root}, "launcher-fixture-helper"), built + "/build/launcher-fixture-helper");
        QVERIFY(QDir().mkpath(root + "/apfs-fuse/build"));
        QVERIFY(QFile::copy(launcher.fileName(), root + "/apfs-fuse/build/launcher-fixture-helper"));
        QCOMPARE(LauncherDiscovery::helperExecutable({root}, "launcher-fixture-helper"), root + "/apfs-fuse/build/launcher-fixture-helper");
    }
    void cleanBuildSource() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid()); QString root = temporary.path();
        QString source = root + "/darling-source", git = QStandardPaths::findExecutable("git");
        QCOMPARE(QProcess::execute(git, {"init", "-b", "main", source}), 0);
        QVERIFY(QDir().mkpath(source + "/src/startup"));
        QFile cmake(source + "/CMakeLists.txt"); QVERIFY(cmake.open(QIODevice::WriteOnly)); cmake.write("fixture"); cmake.close();
        QCOMPARE(QProcess::execute(git, {"-C", source, "add", "."}), 0);
        QCOMPARE(QProcess::execute(git, {"-C", source, "-c", "user.name=Test", "-c", "user.email=test@example.invalid", "commit", "-m", "fixture"}), 0);
        QCOMPARE(QProcess::execute(git, {"-C", source, "remote", "add", "origin", "https://github.com/VibeDarling/darling.git"}), 0);
        QCOMPARE(LauncherDiscovery::cleanSource({root}), source);
        QVERIFY(cmake.open(QIODevice::Append)); cmake.write("dirty"); cmake.close();
        QVERIFY(LauncherDiscovery::cleanSource({root}).isEmpty());
    }
    void volumeDefaults() {
        QCOMPARE(LauncherDiscovery::defaultVolume({"/mounted/macOS"}, ""), QString("/mounted/macOS"));
        QCOMPARE(LauncherDiscovery::defaultVolume({}, ""), QString());
        QCOMPARE(LauncherDiscovery::defaultVolume({"/one", "/two"}, "/two"), QString("/two"));
    }
    void pathDiscovery() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString root = temporary.path();
        QVERIFY(QDir().mkpath(root + "/vibedarling/tools"));
        QVERIFY(QDir().mkpath(root + "/vibedarling/.git"));
        QVERIFY(QDir().mkpath(root + "/vibedarling/src/startup"));
        QFile script(root + "/vibedarling/tools/all-vibedarling-pr-prefix.py"); QVERIFY(script.open(QIODevice::WriteOnly)); script.close();
        QFile cmake(root + "/vibedarling/CMakeLists.txt"); QVERIFY(cmake.open(QIODevice::WriteOnly)); cmake.close();
        QCOMPARE(LauncherDiscovery::scripts({root}), QStringList{script.fileName()});
        QCOMPARE(LauncherDiscovery::sources({root}), QStringList{root + "/vibedarling"});
        QCOMPARE(LauncherDiscovery::newWorkspace(root), root + "/darling-workspace");
        QVERIFY(QDir().mkpath(root + "/darling-workspace"));
        QCOMPARE(LauncherDiscovery::newWorkspace(root), root + "/darling-workspace-2");
        QVERIFY(LauncherDiscovery::sources({root + "/missing"}).isEmpty());
    }
    void preserveDiscoveryInputs() {
        QJsonObject discovery{{"schema", 1}, {"owner", "VibeDarling"}, {"complete", true},
            {"repos", QJsonArray{QJsonObject{{"repo", "darling"}, {"branch", "master"}, {"base", QString(40, 'a')}, {"prs", QJsonArray{QJsonObject{{"number", 7}}}}}}}};
        QJsonObject selected; QString error;
        QVERIFY(LauncherPrefix::selectInputs(discovery, &selected, &error));
        QVERIFY(selected.value("repos").toArray().first().toObject().value("prs").toArray().isEmpty());
        QCOMPARE(discovery.value("repos").toArray().first().toObject().value("prs").toArray().size(), 1);
        discovery.insert("complete", false); QVERIFY(!LauncherPrefix::selectInputs(discovery, &selected, &error));
    }
    void externalBuilder_data() {
        QTest::addColumn<bool>("nested");
        QTest::newRow("default-branches-legacy") << false; QTest::newRow("default-branches-nested") << true;
    }
    void externalBuilder() {
        QFETCH(bool, nested);
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString source = temporary.path() + "/source", workspace = temporary.path() + "/new workspace";
        QVERIFY(QDir().mkpath(source));
        QString script = QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py";
        if (!nested) {
            QFile input(script); QVERIFY(input.open(QIODevice::ReadOnly)); auto bytes = input.readAll(); bytes.replace(", \"resolve-nested\", \"checkout-nested\"", "");
            script = temporary.path() + "/legacy.py"; QFile legacy(script); QVERIFY(legacy.open(QIODevice::WriteOnly)); legacy.write(bytes); legacy.close();
        }
        PrefixBuildRequest request{QStandardPaths::findExecutable("python3"), script, source, workspace, 2, {"-DENABLE_TESTS=ON"}, sha256(script)};
        PrefixBuilder builder; QSignalSpy completed(&builder, &PrefixBuilder::completed), phases(&builder, &PrefixBuilder::phaseChanged);
        builder.start(request); QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);
        QVERIFY2(completed.first()[0].toBool(), qPrintable(completed.first()[1].toString())); QCOMPARE(phases.size(), nested ? 6 : 4);
        QCOMPARE(completed.first()[2].toString(), workspace + "/prefix");
        auto discovery = readJson(workspace + "/refs.discovery.lock.json"), selected = readJson(workspace + "/refs.lock.json");
        QCOMPARE(discovery.value("repos").toArray().first().toObject().value("prs").toArray().size(), 0);
        QCOMPARE(selected.value("repos").toArray().first().toObject().value("prs").toArray().size(), 0);
        auto provenance = readJson(workspace + "/prefix/.darling-launcher/build-provenance.json");
        QCOMPARE(provenance.value("script_sha256").toString().size(), 64);
        if (nested) {
            auto lock = readJson(workspace + "/nested.refs.lock.json"), original = readJson(workspace + "/nested.discovery.lock.json");
            QCOMPARE(lock.value("vibedarling").toArray().first().toObject().value("prs").toArray().size(), 0);
            QCOMPARE(original.value("vibedarling").toArray().first().toObject().value("prs").toArray().size(), 0);
        }
        QCOMPARE(readJson(workspace + "/build-call.json").value("cmake_args").toArray(), QJsonArray{"-DENABLE_TESTS=ON"});
        QVERIFY(QDir(source).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }
    void builderRunsOnlyThePinnedScript() {
        // The script is chosen (and hashed) before the build starts; a change in between must not run.
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString source = temporary.path() + "/source"; QVERIFY(QDir().mkpath(source));
        const QString script = temporary.path() + "/builder.py";
        QVERIFY(QFile::copy(QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py", script));
        const QString pinned = sha256(script);
        QFile original(script); QVERIFY(original.open(QIODevice::ReadOnly)); const QByteArray body = original.readAll(); original.close();
        QFile changed(script); QVERIFY(changed.open(QIODevice::WriteOnly | QIODevice::Truncate));
        changed.write("import pathlib; pathlib.Path(" + QByteArray("'") + QFile::encodeName(temporary.path() + "/ran") + "').write_text('x')\n" + body); changed.close();
        PrefixBuilder builder; QSignalSpy completed(&builder, &PrefixBuilder::completed), phases(&builder, &PrefixBuilder::phaseChanged);
        builder.start({QStandardPaths::findExecutable("python3"), script, source, temporary.path() + "/new", 1, {}, pinned});
        QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000); QVERIFY(!completed.first()[0].toBool());
        QVERIFY2(completed.first()[1].toString().contains("changed after it was selected"), qPrintable(completed.first()[1].toString()));
        QCOMPARE(phases.size(), 0); QVERIFY(!QFileInfo::exists(temporary.path() + "/ran"));
        PrefixBuildRequest unpinned{QStandardPaths::findExecutable("python3"), script, source, temporary.path() + "/new", 1, {}}; QString error;
        QVERIFY(!LauncherPrefix::validateRequest(unpinned, &error));
    }
    void stopOnIntegrationFailure() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString source = temporary.path() + "/source"; QVERIFY(QDir().mkpath(source));
        QFile marker(source + "/fail-checkout"); QVERIFY(marker.open(QIODevice::WriteOnly)); marker.close();
        PrefixBuilder builder; QSignalSpy completed(&builder, &PrefixBuilder::completed), phases(&builder, &PrefixBuilder::phaseChanged);
        const QString fixture = QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py";
        builder.start({QStandardPaths::findExecutable("python3"), fixture, source, temporary.path() + "/new", 1, {}, sha256(fixture)});
        QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000); QVERIFY(!completed.first()[0].toBool()); QCOMPARE(phases.size(), 3);
        QVERIFY(!QFileInfo::exists(temporary.path() + "/new/build-call.json"));
    }
    void refuseExistingOrSharedWorkspace() {
        QTemporaryDir temporary; QVERIFY(temporary.isValid());
        QString source = temporary.path() + "/source"; QVERIFY(QDir().mkpath(source));
        const QString fixture = QString(TEST_SOURCE_DIR) + "/tests/fixtures/prefix_builder.py";
        PrefixBuildRequest request{QStandardPaths::findExecutable("python3"), fixture, source, source, 1, {}, sha256(fixture)}; QString error;
        QVERIFY(!LauncherPrefix::validateRequest(request, &error));
        request.workspace = source + "/new"; QVERIFY(!LauncherPrefix::validateRequest(request, &error));
        request.workspace = temporary.path() + "/new"; request.cmakeArguments = {"shell-command"}; QVERIFY(!LauncherPrefix::validateRequest(request, &error));
    }
};
QTEST_GUILESS_MAIN(PrefixTest)
#include "prefix_test.moc"
