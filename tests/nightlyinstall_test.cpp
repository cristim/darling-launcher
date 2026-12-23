// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlybucket.h"
#include "nightlyinstall.h"
#include "core.h"
#include "discovery.h"
#include "prefixgate.h"
#include "log.h"
#include "manifest.h"
#include "nightliescli.h"
#include "nightly_fixture.h"
#include "diskfloor.h"
#include "nightlystore.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <sys/stat.h>
using namespace LauncherReleases;
namespace {
const QString build = "20261221-a187a99405";
void write(const QString &path, const QByteArray &contents, mode_t mode = 0644) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(contents);
    file.close();
    QCOMPARE(chmod(QFile::encodeName(path).constData(), mode), 0);
}
// Synthetic archives shaped like the real ones: rooted at ./, bin/darling setuid. Nothing in them is ever run.
struct Fixture {
    QTemporaryDir temporary;
    QString root = temporary.path(), machoTree = root + "/macho", hostTree = root + "/host";
    LauncherNightly::Request request;
    LauncherNightly::DiskCheck diskFloor = [](const QString &, qint64) { return QString(); };
    LauncherNightly::Result install() { return LauncherNightly::install(request, diskFloor); }
    Fixture() {
        const QString guest = machoTree + "/opt/darling/libexec/darling/";
        write(guest + "private/etc/hosts", "guest");
        write(guest + "usr/bin/write", "x", 02755);
        QDir().mkpath(guest + "private/tmp");
        chmod(QFile::encodeName(guest + "private/tmp").constData(), 01777);
        QFile::link("/Volumes/SystemRoot/dev", guest + "dev");
        write(hostTree + "/opt/darling/bin/darling", "host", 04755);
        request.macho = root + "/darling-" + build + "-macho.tar.xz";
        request.host = root + "/darling-" + build + "-host-x86_64.tar.xz";
        request.sums = root + "/SHA256SUMS";
        request.dataRoot = root;
        request.arch = "x86_64";
    }
    void pack() {
        QByteArray sums;
        for (const auto &[tree, archive] : {std::pair(machoTree, request.macho), std::pair(hostTree, request.host)}) {
            QCOMPARE(QProcess::execute("tar", {"-cJf", archive, "--owner=0", "--group=0", "-C", tree, "."}), 0);
            QFile file(archive);
            QVERIFY(file.open(QIODevice::ReadOnly));
            sums += QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex() + "  " + QFileInfo(archive).fileName().toUtf8() + "\n";
        }
        write(request.sums, sums);
    }
    QString runtimes() const { return request.dataRoot + "/runtimes"; }
    QString runtime() const { return runtimes() + "/nightly-" + build; }
    // The error of an install that must leave nothing behind.
    QString refused() {
        const auto result = install();
        const QStringList left = QDir(runtimes()).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
        if (result.status == InstallStatus::Installed || !result.runtime.isEmpty() || !left.isEmpty()) return "not refused cleanly: " + left.join(' ');
        return result.error;
    }
};
unsigned modeOf(const QString &path) {
    struct stat info;
    return lstat(QFile::encodeName(path).constData(), &info) == 0 ? info.st_mode & 07777 : ~0u;
}
}
class NightlyInstallTest : public QObject {
    Q_OBJECT
    QTemporaryDir isolated;
private slots:
    // The store reads the launcher's settings; never the real ones.
    void initTestCase() {
        QVERIFY(isolated.isValid());
        qputenv("HOME", isolated.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", (isolated.path() + "/config").toUtf8());
    }
    void installsBothArchivesAsOneTree() {
        Fixture f; f.pack();
        QList<qint64> asked;
        f.diskFloor = [&](const QString &path, qint64 needed) { asked << (path == f.runtimes() ? needed : -1); return QString(); };
        // Leftovers of a killed install are reclaimed.
        write(f.runtime() + ".partial/opt/junk", "x");
        QVERIFY(QDir().mkdir(f.runtime() + ".partial.made"));
        write(f.runtimes() + "/.archive-abcdef/junk", "x");
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        QCOMPARE(result.status, InstallStatus::Installed);
        QCOMPARE(result.runtime, f.runtime());
        QCOMPARE(runtimeLayoutError(f.runtime(), nightlyLayout()), QString());
        QCOMPARE(QDir(f.runtimes()).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{"nightly-" + build});
        for (const char *path : {"bin/darling", "libexec/darling/usr/bin/write", "libexec/darling/private/tmp"})
            QCOMPARE(modeOf(f.runtime() + "/opt/darling/" + path) & 07000, 0u);
        QCOMPARE(QFile::symLinkTarget(f.runtime() + "/opt/darling/libexec/darling/dev"), QString("/Volumes/SystemRoot/dev"));
        QFile file(f.runtime() + "/nightly-receipt.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto receipt = QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(receipt.value("date").toString(), QString("20261221"));
        QCOMPARE(receipt.value("commit").toString(), QString("a187a99405"));
        QCOMPARE(receipt.value("unpacked_bytes").toInteger(), qint64(10));
        QCOMPARE(receipt.value("archives").toArray().size(), 2);
        QCOMPARE(receipt.value("signed"), QJsonValue(false));
        QCOMPARE(receipt.value("programs").toObject(),
                 (QJsonObject{{"darling", QString::fromLatin1(QCryptographicHash::hash("host", QCryptographicHash::Sha256).toHex())}}));
        // every entry of the guest tree, and the receipt names exactly this file
        QByteArray all;
        QStringList listed;
        QString why;
        QVERIFY2(Manifest::load(f.runtimes(), "nightly-" + build + ".manifest", [&](const Manifest::Entry &e) {
            listed << QString::fromUtf8(e.path);
            all += Manifest::shipped(e);
            return e.type() != Manifest::Type::File || !e.sha256.isEmpty();
        }, &why), qPrintable(why));
        const QByteArray digest = QCryptographicHash::hash(all, QCryptographicHash::Sha256).toHex();
        QCOMPARE(listed, QStringList({"dev", "private", "private/etc", "private/etc/hosts", "private/tmp", "usr", "usr/bin", "usr/bin/write"}));
        QCOMPARE(receipt.value("manifest_sha256").toString().toLatin1(), digest);
        // taken after the special bits were cleared, and publishing does not change it
        int rehashed = -1;
        QCOMPARE(Manifest::changes(f.runtime() + "/opt/darling/libexec/darling", f.runtimes(), "nightly-" + build + ".manifest", digest, &rehashed), QString());
        QCOMPARE(rehashed, 0);
        QCOMPARE(asked.size(), 2);
        QCOMPARE(asked[0], QFileInfo(f.request.macho).size() + QFileInfo(f.request.host).size());
        QCOMPARE(asked[1], qint64(10));
        QVERIFY(f.install().error.contains("already exists"));
    }
    void namesAndDigestsMustMatchOneBuild() {
        Fixture f; f.pack();
        const auto good = f.request;
        f.request.arch = "riscv64";
        QVERIFY(f.refused().contains("no host archive for riscv64"));
        f.request = good; f.request.arch = "aarch64";
        QVERIFY(f.refused().contains("is not a nightly host-arm64 archive name"));
        f.request = good; std::swap(f.request.macho, f.request.host);
        QVERIFY(f.refused().contains("is not a nightly macho archive name"));
        f.request = good; f.request.host = f.root + "/darling-20261220-a187a99405-host-x86_64.tar.xz";
        QVERIFY(f.refused().contains("different builds"));
        f.request = good;
        QFile sums(f.request.sums);
        QVERIFY(sums.open(QIODevice::ReadOnly));
        const QByteArray text = sums.readAll(), first = text.left(text.indexOf('\n') + 1), second = text.mid(first.size());
        sums.close();
        write(f.request.sums, first);
        QVERIFY(f.refused().contains("does not list"));
        write(f.request.sums, first + QByteArray(64, '0') + second.mid(64));
        QVERIFY(f.refused().contains("SHA-256 mismatch"));
        write(f.request.sums, text + first);
        QVERIFY(f.refused().contains("twice"));
        write(f.request.sums, text + "not a digest line\n");
        QVERIFY(f.refused().contains("unparsable line"));
        write(f.request.sums, QByteArray(65 * 1024, '\n') + text);
        QVERIFY(f.refused().contains("larger than"));
        write(f.request.sums, text);
        QVERIFY(QFile::rename(f.request.sums, f.root + "/real-sums") && QFile::link(f.root + "/real-sums", f.request.sums));
        QVERIFY(f.refused().contains("symlink"));
    }
    void capsPreflightAndCancelStop() {
        Fixture f; f.pack();
        const auto good = f.request;
        f.request.maxArchive = QFileInfo(f.request.host).size() - 1;
        QVERIFY(f.refused().contains("larger than"));
        f.request = good; f.request.maxUnpacked = 9;
        QVERIFY(f.refused().contains("more than the limit of 9"));
        f.request = good;
        for (int stopAt : {1, 2}) {
            int calls = 0;
            f.diskFloor = [&](const QString &, qint64) { return ++calls == stopAt ? QString("disk floor") : QString(); };
            QCOMPARE(f.refused(), QString("disk floor"));
            QCOMPARE(calls, stopAt);
        }
        f.diskFloor = [](const QString &, qint64) { return QString(); };
        f.request.cancelled = [&] { return QFileInfo::exists(f.runtime() + ".partial/opt"); };
        auto result = f.install();
        QCOMPARE(result.status, InstallStatus::Cancelled);
        QVERIFY(!QFileInfo::exists(f.runtime() + ".partial") && !QFileInfo::exists(f.runtime()));
        f.request.cancelled = [&] { return QFileInfo::exists(f.runtime() + ".partial/nightly-receipt.json"); };
        result = f.install();
        QCOMPARE(result.status, InstallStatus::Cancelled);
        QVERIFY(!QFileInfo::exists(f.runtime() + ".partial") && !QFileInfo::exists(f.runtime()));
        QVERIFY(!QFileInfo::exists(f.runtime() + ".partial.made"));
    }
    // As on a full disk: no runtime may appear without its manifest.
    void noRuntimeAppearsWithoutItsManifest() {
        Fixture f; f.pack();
        const QString manifest = f.runtime() + ".manifest";
        QVERIFY(QDir().mkpath(manifest + ".new"));
        QVERIFY(f.install().error.startsWith("cannot write the file manifest: "));
        QVERIFY(!QFileInfo::exists(f.runtime()) && !QFileInfo::exists(f.runtime() + ".partial") && !QFileInfo::exists(f.runtime() + ".partial.made"));
        QVERIFY(QDir().rmdir(manifest + ".new"));
        // and nowhere to put it in the end
        QVERIFY(QDir().mkpath(manifest));
        QVERIFY(f.install().error.startsWith("cannot write the file manifest: "));
        QVERIFY(!QFileInfo::exists(f.runtime()) && !QFileInfo::exists(manifest + ".new") && !QFileInfo::exists(f.runtime() + ".partial"));
        QVERIFY(QDir().rmdir(manifest));
        // cancelled while the manifest is being written, which is when its temporary file exists
        f.request.cancelled = [&] { return !QDir(f.runtimes()).entryList({".tmp.*"}, QDir::Files | QDir::Hidden).isEmpty(); };
        const auto result = f.install();
        QCOMPARE(result.status, InstallStatus::Cancelled);
        QCOMPARE(result.error, QString("Cancelled"));
        QVERIFY(!QFileInfo::exists(f.runtime()) && !QFileInfo::exists(manifest) && !QFileInfo::exists(f.runtime() + ".partial"));
        QCOMPARE(QDir(f.runtimes()).entryList({".tmp.*"}, QDir::Files | QDir::Hidden), QStringList());
    }
    // The way the refusal names: move the folder out, install the same id again. The prefix and its record stay.
    void installingAgainIsTheWayOutOfARefusal_data() {
        QTest::addColumn<bool>("linked");
        QTest::newRow("runtimes folder") << false;
        QTest::newRow("runtimes on another disk, through a link") << true;
    }
    void installingAgainIsTheWayOutOfARefusal() {
        QFETCH(bool, linked);
        Fixture f;
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        f.request.dataRoot = LauncherDiscovery::dataRoot();
        if (linked) QVERIFY(QDir().mkpath(f.root + "/disk") && QDir().mkpath(f.request.dataRoot) && QFile::link(f.root + "/disk", f.runtimes()));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darling", fakeDarling("exit 0"), true));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darlingserver", "#!/bin/sh\n", true));
        f.pack();
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        const QString launcher = NightlyRuntime::launcherPath(result.runtime), prefix = f.root + "/prefix", manifest = result.runtime + ".manifest";
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin:/bin");
        env.insert("DPREFIX", prefix);
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        PrefixGate::Start gate;
        QString error;
        QVERIFY(NightlyRuntime::recordRuntime(launcher, prefix, &error));
        QVERIFY2(NightlyRuntime::beforeStart(launcher, prefix, env, gate, &error), qPrintable(error));
        gate.unlock();
        const auto read = [](const QString &path) { QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray(); };
        const QByteArray receipt = read(result.runtime + "/nightly-receipt.json"), kept = read(manifest);
        const auto digest = [](const QByteArray &json) { return QJsonDocument::fromJson(json).object().value("manifest_sha256").toString(); };
        const QDir records(f.request.dataRoot + "/prefix-records");
        const QByteArray record = read(records.filePath(records.entryList(QDir::Files).value(0)));
        QVERIFY(record.contains(digest(receipt).toLatin1()) && !digest(receipt).isEmpty());

        // a cancelled install, and one refused at the end, leave the kept manifest as it is
        const QString aside = f.root + "/aside";
        QVERIFY(QDir().rename(result.runtime, aside));
        f.request.cancelled = [&] { return QFileInfo::exists(f.runtime() + ".partial/nightly-receipt.json"); };
        QCOMPARE(f.install().status, InstallStatus::Cancelled);
        QCOMPARE(read(manifest), kept);
        QVERIFY(!QFileInfo::exists(manifest + ".new"));
        f.request.cancelled = {};
        int asked = 0;
        f.diskFloor = [&](const QString &, qint64) {
            if (++asked == 2) // three other installs finish while this one is unpacking
                for (int i = 1; i <= NightlyStore::kLimit; ++i)
                    write(f.runtimes() + QString("/nightly-2026010%1-000000000%1/nightly-receipt.json").arg(i), QString(R"({"date":"2026010%1","commit":"000000000%1"})").arg(i).toUtf8());
            return QString();
        };
        QVERIFY(f.install().error.contains("limit 3"));
        QCOMPARE(read(manifest), kept);
        QVERIFY(!QFileInfo::exists(manifest + ".new"));
        for (int i = 1; i <= NightlyStore::kLimit; ++i) QVERIFY(QDir(f.runtimes() + QString("/nightly-2026010%1-000000000%1").arg(i)).removeRecursively());
        f.diskFloor = [](const QString &, qint64) { return QString(); };
        QVERIFY(QDir().rename(aside, result.runtime));

        // as after a restore that left the manifest out: nothing to undo
        QVERIFY(QFile::remove(manifest));
        const QString problem = NightlyRuntime::preflight(launcher, env);
        QVERIFY2(problem.contains("move " + result.runtime + " out of " + f.runtimes() + " and install nightly-" + build + " again"), qPrintable(problem));
        QVERIFY(QDir().rename(result.runtime, aside));
        QTest::qSleep(20);
        QCOMPARE(f.install().error, QString());
        // other times and inodes, the same shipped files
        QVERIFY(read(manifest) != kept);
        QCOMPARE(digest(read(result.runtime + "/nightly-receipt.json")), digest(receipt));
        QVERIFY(!NightlyRuntime::prefixUpdate(launcher, prefix).needed());
        QVERIFY2(NightlyRuntime::beforeStart(launcher, prefix, env, gate, &error), qPrintable(error));
        gate.unlock();
        QCOMPARE(read(records.filePath(records.entryList(QDir::Files).value(0))), record);

        // a crash between publishing and placing the new manifest leaves the earlier one, which still serves
        QVERIFY(writeFile(manifest, kept));
        QCOMPARE(NightlyRuntime::preflight(launcher, env), QString());

        // over a kept manifest, which the new one replaces once it is published
        QVERIFY(QDir().rename(result.runtime, f.root + "/aside-again"));
        QTest::qSleep(20);
        QCOMPARE(f.install().error, QString());
        QVERIFY(read(manifest) != kept && !QFileInfo::exists(manifest + ".new"));
        QCOMPARE(NightlyRuntime::preflight(launcher, env), QString());

        // Repair does not stop a prefix it could not start again.
        QVERIFY(writeFile(result.runtime + "/opt/darling/libexec/darling/private/etc/hosts", "other"));
        QVERIFY(QFile::remove(prefix + ".calls"));
        const auto steps = LauncherCore::repairPrefix(launcher, {}, prefix);
        QCOMPARE(steps.size(), 1);
        QVERIFY2(!steps.first().ok && steps.first().detail.contains("private/etc/hosts was changed"), qPrintable(steps.first().detail));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
    }
    // Nobody waits for the answer, so the files are not read to the end.
    void aCheckWhoseAskerIsGoneIsCancelled() {
        Fixture f;
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        f.request.dataRoot = LauncherDiscovery::dataRoot();
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darling", fakeDarling("exit 0"), true));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darlingserver", "#!/bin/sh\n", true));
        f.pack();
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin:/bin");
        env.insert("DPREFIX", f.root + "/prefix");
        auto context = std::make_unique<QObject>();
        bool answered = false;
        HeldWorkers workers;
        NightlyRuntime::beforeStartAsync(NightlyRuntime::launcherPath(result.runtime), f.root + "/prefix", env, context.get(),
                                         [&](std::unique_ptr<PrefixGate::Start>, const QString &) { answered = true; });
        context.reset();
        workers.release();
        QCoreApplication::processEvents();
        QVERIFY(!answered && !QFileInfo::exists(f.root + "/prefix.calls"));
        QFile log(LauncherLog::path());
        QVERIFY(log.open(QIODevice::ReadOnly));
        const QByteArray lines = log.readAll();
        QVERIFY2(lines.contains("the files cannot be checked: Cancelled"), lines.constData());
    }
    // From the install to the start that is refused.
    void aChangedNightlyIsNotStarted() {
        Fixture f;
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        f.request.dataRoot = LauncherDiscovery::dataRoot();
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darling", fakeDarling("exit 0"), true));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darlingserver", "#!/bin/sh\n", true));
        f.pack();
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        const QString launcher = NightlyRuntime::launcherPath(result.runtime), prefix = f.root + "/prefix";
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin:/bin");
        env.insert("DPREFIX", prefix);
        QCOMPARE(NightlyRuntime::preflight(launcher, env), QString());
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(launcher, prefix, &error), qPrintable(error));
        const QString hosts = result.runtime + "/opt/darling/libexec/darling/private/etc/hosts";
        const QDateTime before = QFileInfo(hosts).lastModified();
        QTest::qSleep(20);
        QFile file(hosts);
        QVERIFY(file.open(QIODevice::ReadWrite) && file.write("GUEST") == 5 && file.flush()
                && file.setFileTime(before.addYears(-1), QFileDevice::FileModificationTime));
        file.close();
        QVERIFY(QFile::remove(prefix + ".calls"));
        const QString problem = NightlyRuntime::preflight(launcher, env);
        QVERIFY2(problem.contains("Nothing was started") && problem.contains("private/etc/hosts was changed"), qPrintable(problem));
        QVERIFY(!QFileInfo::exists(prefix + ".calls"));
        QFile log(LauncherLog::path());
        QVERIFY(log.open(QIODevice::ReadOnly));
        const QByteArray lines = log.readAll();
        QVERIFY2(lines.contains("ms, 0 hashed again") && lines.contains("ms, 1 hashed again: private/etc/hosts was changed"), lines.constData());
    }
    // The cases tests/darling_run/test_manifest.py runs too: what is done to bin/ of an installed nightly, or to its receipt.
    void aChangedProgramIsNotStarted_data() {
        QTest::addColumn<QJsonObject>("how");
        QFile file(QStringLiteral(TEST_SOURCE_DIR) + "/tests/nightly_program_cases.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonArray cases = QJsonDocument::fromJson(file.readAll()).array();
        QVERIFY(!cases.isEmpty());
        for (const QJsonValue &one : cases) QTest::newRow(qPrintable(one["name"].toString())) << one.toObject();
    }
    void aChangedProgramIsNotStarted() {
        QFETCH(QJsonObject, how);
        Fixture f;
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        f.request.dataRoot = LauncherDiscovery::dataRoot();
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darling", fakeDarling("exit 0"), true));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/darlingserver", "#!/bin/sh\n", true));
        QVERIFY(writeFile(f.hostTree + "/opt/darling/bin/tool", "tool", true));
        f.pack();
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        const QString launcher = NightlyRuntime::launcherPath(result.runtime), bin = result.runtime + "/opt/darling/bin/";
        const QString action = how["do"].toString(), name = how["file"].toString();
        if (action == "change") {
            const QDateTime before = QFileInfo(bin + name).lastModified();
            QFile file(bin + name);
            QVERIFY(file.open(QIODevice::ReadWrite));
            QByteArray content = file.readAll();
            content.back() = content.back() ^ 1;
            QVERIFY(file.seek(0) && file.write(content) == content.size() && file.flush()
                    && file.setFileTime(before, QFileDevice::FileModificationTime));
        }
        if (action == "add") QVERIFY(writeFile(bin + name, "new"));
        if (action == "add-folder") QVERIFY(writeFile(bin + name + "/inside", "new"));
        if (action == "remove") QVERIFY(QFile::remove(bin + name));
        // The same content, reached through a link.
        if (action == "link") QVERIFY(QFile::rename(bin + name, f.root + "/aside") && QFile::link(f.root + "/aside", bin + name));
        QFile file(result.runtime + "/nightly-receipt.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        QJsonObject receipt = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        if (how.contains("programs")) receipt.insert("programs", how["programs"]);
        if (how["drop_programs"].toBool()) receipt.remove("programs");
        QVERIFY(writeFile(result.runtime + "/nightly-receipt.json", QJsonDocument(receipt).toJson()));
        QFile::remove(LauncherLog::path());
        const QString problem = NightlyRuntime::changedFiles(launcher), expected = how["expect"].toString();
        if (expected.isEmpty()) QCOMPARE(problem, QString());
        else QVERIFY2(problem.contains("Nothing was started") && problem.contains(expected), qPrintable(problem));
        QFile log(LauncherLog::path());
        QCOMPARE(log.open(QIODevice::ReadOnly) && log.readAll().contains("without hashes of its programs"), how["drop_programs"].toBool());
    }
    void unsafeContentIsRefused() {
        // tar lists the folder alias itself, so the link collides with it; prefix_test covers writes through a link.
        { Fixture f; QFile::link("bin", f.machoTree + "/opt/darling/alias"); write(f.hostTree + "/opt/darling/alias/x", "x"); f.pack();
          QVERIFY(f.refused().contains("listed twice: opt/darling/alias")); }
        { Fixture f; write(f.machoTree + "/opt/darling/bin/darling", "twice"); f.pack(); QVERIFY(f.refused().contains("listed twice")); }
        { Fixture f; write(f.hostTree + "/opt/darling/bin/other", "x", 04755); f.pack(); QVERIFY(f.refused().contains("unexpected setuid")); }
        // Every start would refuse these.
        { Fixture f; QVERIFY(QFile::link("darling", f.hostTree + "/opt/darling/bin/alias")); f.pack();
          QVERIFY2(f.refused().contains("bin/alias is not a regular file"), "a link in bin"); }
        { Fixture f; write(f.hostTree + "/opt/darling/bin/sub/x", "x"); f.pack();
          QVERIFY2(f.refused().contains("bin/sub is not a regular file"), "a folder in bin"); }
        // Passes the listing but not the check of what was extracted.
        { Fixture f; QFile::remove(f.hostTree + "/opt/darling/bin/darling"); write(f.hostTree + "/opt/darling/bin/darling", "host", 0644); f.pack();
          QVERIFY(f.refused().contains("executable")); }
    }
    void leftoversNeedTheLaunchersMarker() {
        Fixture f; f.pack();
        write(f.runtime() + ".partial/opt/junk", "x");
        QVERIFY(f.install().error.contains("left it behind"));
        QVERIFY(QFileInfo::exists(f.runtime() + ".partial/opt/junk"));
        QVERIFY(QDir().mkdir(f.runtime() + ".partial.made"));
        // Markers of other builds, left by a kill after publishing: only an empty one goes.
        const QString orphan = f.runtimes() + "/nightly-20260101-0000000001.partial.made", used = f.runtimes() + "/nightly-20260102-0000000002.partial.made";
        QVERIFY(QDir().mkdir(orphan));
        write(used + "/kept", "x");
        QCOMPARE(f.install().error, QString());
        QVERIFY(!QFileInfo::exists(f.runtime() + ".partial.made"));
        QVERIFY(!QFileInfo::exists(orphan));
        QVERIFY(QFileInfo::exists(used + "/kept"));
    }
    void storeLimitAndInheritedOptions() {
        Fixture f; f.pack();
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8()); qputenv("TAR_OPTIONS", "--exclude=darling");
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); qunsetenv("TAR_OPTIONS"); });
        for (int i = 1; i <= NightlyStore::kLimit; ++i)
            write(f.runtimes() + QString("/nightly-2026010%1-000000000%1/nightly-receipt.json").arg(i), QString(R"({"date":"2026010%1","commit":"000000000%1"})").arg(i).toUtf8());
        // Refused before the disk is even asked for room, so nothing was unpacked.
        int asked = 0;
        f.diskFloor = [&](const QString &, qint64) { ++asked; return QString(); };
        QVERIFY(f.install().error.contains("limit 3"));
        QCOMPARE(asked, 0);
        QVERIFY(QDir(f.runtimes() + "/nightly-20260101-0000000001").removeRecursively());
        QCOMPARE(f.install().error, QString());
        QCOMPARE(asked, 2);
    }
    void publishRechecksTheStoreLimit() {
        Fixture f; f.pack();
        int calls = 0;
        // Three other installs finish while this one is unpacking.
        f.diskFloor = [&](const QString &, qint64) {
            if (++calls != 2) return QString();
            for (int i = 1; i <= NightlyStore::kLimit; ++i)
                write(f.runtimes() + QString("/nightly-2026010%1-000000000%1/nightly-receipt.json").arg(i), QString(R"({"date":"2026010%1","commit":"000000000%1"})").arg(i).toUtf8());
            return QString();
        };
        QVERIFY(f.install().error.contains("limit 3"));
        QVERIFY(!QFileInfo::exists(f.runtime()) && !QFileInfo::exists(f.runtime() + ".partial") && !QFileInfo::exists(f.runtime() + ".partial.made"));
    }
    void unpackingStopsAtTheVettedTotal() {
        Fixture f; f.pack();
        write(f.hostTree + "/opt/darling/bin/darling", "host!", 0755);
        const QString bigger = f.root + "/bigger.tar.xz";
        QCOMPARE(QProcess::execute("tar", {"-cJf", bigger, "--owner=0", "--group=0", "-C", f.hostTree, "."}), 0);
        int calls = 0;
        // Swaps the private copy after it was vetted, which nothing but this test can do.
        f.diskFloor = [&](const QString &root, qint64) {
            if (++calls < 2) return QString();
            for (const QString &folder : QDir(root).entryList({".archive-*"}, QDir::Dirs | QDir::Hidden)) {
                const QString copy = root + "/" + folder + "/" + QFileInfo(f.request.host).fileName();
                if (!QFile::remove(copy) || !QFile::copy(bigger, copy)) return QString("swap failed");
            }
            return QString();
        };
        QCOMPARE(f.refused(), QString("extraction wrote more than 10 bytes"));
    }
    void storeAcceptsTheInstalledNightly() {
        Fixture f; f.pack();
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        const QString data = LauncherDiscovery::dataRoot(), proc = f.root + "/proc", id = "nightly-" + build;
        QVERIFY(data.startsWith(f.root));
        write(proc + "/self/mountinfo", "");
        QVERIFY(QDir().mkpath(proc + "/1"));
        f.request.dataRoot = data;
        const auto result = f.install();
        QCOMPARE(result.error, QString());
        QCOMPARE(result.id, id);
        QString output, errors;
        QTextStream out(&output), err(&errors);
        QCOMPARE(nightliesMain({"installed"}, out, err), 0);
        QVERIFY(output.startsWith(id + "\t2026-12-21\ta187a99405\t"));
        // What `remove <id> --yes` calls, with a fake /proc so that processes of this machine cannot change the answer.
        QString report, error;
        QVERIFY2(NightlyStore::remove(data, id, true, &report, &error, proc), qPrintable(error));
        QVERIFY(!QFileInfo::exists(result.runtime));
        QVERIFY(QFileInfo::exists(result.runtime + ".manifest")); // what the prefix was built from is still known
        QVERIFY(NightlyStore::installed(data, proc).isEmpty());
    }
    void commandLine() {
        Fixture f; f.request.arch = hostArchitecture();
        if (f.request.arch != "x86_64") f.request.host.replace("x86_64", "arm64");
        f.pack();
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        QString output, errors;
        QTextStream out(&output), err(&errors);
        const QStringList args{"install", "--macho", f.request.macho, "--host", f.request.host, "--sums", f.request.sums};
        for (const QStringList &bad : {QStringList{"install"}, args.mid(0, 5), args + QStringList{"--sums", "x"}, QStringList{"install", "--macho", "a", "--macho", "b", "--host", "c"}, QStringList{"install", "--what", "a"} + args.mid(3)})
            QCOMPARE(nightliesMain(bad, out, err), 2);
        QVERIFY(errors.contains("nightly install --macho") && errors.contains("not signed"));
        output.clear();
        QCOMPARE(nightliesMain({"install", "--json"}, out, err), 2);
        QCOMPARE(QJsonDocument::fromJson(output.toUtf8()).object().value("error").toObject().value("code").toString(), QString("invalid-input"));
        const QString floor = DiskFloor::error(f.root, 1 << 20);
        if (!floor.isEmpty()) QSKIP(qPrintable(floor));  // the command always applies the real disk floor
        output.clear(); errors.clear();
        QCOMPARE(nightliesMain(args, out, err), 0);
        QVERIFY(errors.contains("not signed") && output.startsWith("installed "));
        output.clear();
        QCOMPARE(nightliesMain(args + QStringList{"--json"}, out, err), 3);
        const auto refusal = QJsonDocument::fromJson(output.toUtf8()).object().value("error").toObject();
        QCOMPARE(refusal.value("code").toString(), QString("refused"));
        QVERIFY(refusal.value("message").toString().contains("already exists"));
    }
    void buildsWithoutStatusAreMarkedAndNeverFetched() {
        QTemporaryDir home; const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", home.path().toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        const QString stem = "darling-20261217-a187a99405-macho.tar.xz";
        FakeBucket bucket;
        bucket.files["list"] = QJsonDocument(QJsonObject{{"objects", QJsonArray{QJsonObject{{"name", "nightly/20261217/" + stem}, {"size", 1}, {"timeModified", "2026-12-17T01:00:00.000Z"}}}}}).toJson();
        QString output, errors;
        QTextStream out(&output), err(&errors);
        QCOMPARE(nightliesMainAt(bucket.url(), {"list"}, out, err), 0);
        QVERIFY2(output.contains("\ttoo-old\t"), qPrintable(output));
        const int requests = bucket.requests.size();
        QCOMPARE(nightliesMainAt(bucket.url(), {"install", "nightly-20261217-a187a99405"}, out, err), 3);
        QVERIFY2(errors.contains("is too old"), qPrintable(errors));
        QCOMPARE(bucket.requests.size(), requests);
        Fixture f;
        f.request.macho.replace("20261221", "20261217"); f.request.host.replace("20261221", "20261217");
        f.pack();
        QVERIFY(f.refused().contains("is too old"));
    }
    void installsAnIdFromTheBucket() {
        Fixture f; f.request.arch = hostArchitecture();
        if (f.request.arch != "x86_64") f.request.host.replace("x86_64", "arm64");
        f.pack();
        const QByteArray previous = qgetenv("HOME");
        qputenv("HOME", f.root.toUtf8());
        const auto restore = qScopeGuard([&] { qputenv("HOME", previous); });
        const QString floor = DiskFloor::error(f.root, 1 << 20);
        if (!floor.isEmpty()) QSKIP(qPrintable(floor));
        const QString data = LauncherDiscovery::dataRoot(), id = "nightly-" + build;
        const QString macho = QFileInfo(f.request.macho).fileName(), sums = "darling-" + build + "-SHA256SUMS";
        FakeBucket bucket;
        const auto publish = [&](const QByteArray &sumsText) {
            QJsonArray objects;
            const auto add = [&](const QString &name, const QByteArray &bytes) {
                bucket.files[name] = bytes;
                objects << QJsonObject{{"name", "nightly/20261221/" + name}, {"size", bytes.size()}, {"timeModified", "2026-12-21T01:03:00.000Z"},
                                       {"md5", QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Md5).toBase64())}};
            };
            for (const QString &path : {f.request.macho, f.request.host}) {
                QFile file(path);
                QVERIFY(file.open(QIODevice::ReadOnly));
                add(QFileInfo(path).fileName(), file.readAll());
            }
            add(sums, sumsText);
            bucket.files["list"] = QJsonDocument(QJsonObject{{"objects", objects}}).toJson();
        };
        QFile file(f.request.sums);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        QString output, errors;
        QTextStream out(&output), err(&errors);
        const auto install = [&](const QString &which) {
            output.clear(); errors.clear();
            const int code = nightliesMainAt(bucket.url(), {"install", which, "--json"}, out, err);
            const auto reply = QJsonDocument::fromJson(output.toUtf8()).object(); // one object and nothing else
            return qMakePair(code, code ? reply.value("error").toObject() : reply.value("data").toObject());
        };
        publish(QByteArray(64, '0') + good.mid(64)); // the digest of the macho archive is wrong
        auto got = install(id);
        QCOMPARE(got.first, 3);
        QVERIFY2(got.second.value("message").toString().contains("SHA-256"), qPrintable(output));
        QVERIFY(!QFileInfo::exists(data + "/downloads/" + macho) && !QFileInfo::exists(data + "/downloads/" + macho + ".part"));
        QVERIFY(QFileInfo::exists(data + "/downloads/" + sums) && !QFileInfo::exists(data + "/runtimes/" + id));
        // A host archive whose launcher is not executable downloads fine and is refused by the install.
        const QString launcher = f.hostTree + "/opt/darling/bin/darling";
        const auto repack = [&](mode_t mode) {
            QFile::remove(launcher);
            write(launcher, "host", mode);
            f.pack();
            QFile packed(f.request.sums);
            QVERIFY(packed.open(QIODevice::ReadOnly));
            publish(packed.readAll());
        };
        repack(0644);
        got = install(id);
        QVERIFY2(got.second.value("message").toString().contains("stay in " + data + "/downloads"), qPrintable(output));
        repack(04755);
        got = install(id);
        QVERIFY2(got.first == 0, qPrintable(output + errors));
        QCOMPARE(got.second.value("id").toString(), id);
        QCOMPARE(got.second.value("signed"), QJsonValue(false));
        QVERIFY(errors.contains("downloaded 100%"));
        QVERIFY(QFileInfo::exists(data + "/runtimes/" + id + "/opt/darling/bin/darling"));
        QCOMPARE(QDir(data + "/downloads").entryList(QDir::Files), QStringList{id + ".lock"});
        const int before = bucket.count(macho);
        QVERIFY(install(id).second.value("message").toString().contains("already exists"));
        QVERIFY(install("nightly-20261231-0000000000").second.value("message").toString().contains("there is no nightly"));
        QCOMPARE(bucket.count(macho), before);
        const int requests = bucket.requests.size();
        QCOMPARE(install("nightly-2026-x").first, 2);
        QCOMPARE(bucket.requests.size(), requests);
    }
};
QTEST_GUILESS_MAIN(NightlyInstallTest)
#include "nightlyinstall_test.moc"
