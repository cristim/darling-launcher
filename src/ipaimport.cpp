// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipaimport.h"
#include "core.h"
#include "diskfloor.h"
#include "macho.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QtConcurrent>

static void initIpaResources() { Q_INIT_RESOURCE(ipa_tools); } // not allowed inside a namespace

namespace {
const QString kCancelled = "The import was cancelled.";

// Why the app is never started, from what the header of its executable says; empty: it may be (a Mac app only).
QString blockReason(const QString &executable, bool mac) {
    QFile file(executable);
    uchar *map = QFileInfo(executable).isFile() && file.open(QIODevice::ReadOnly) ? file.map(0, file.size()) : nullptr;
    QString ignored;
    MachO::Platform platform = MachO::Platform::Mac;
    // An iPhone or iPad app is never started, so only its arm64 code is looked at.
    const auto state = map ? MachO::encryption(QByteArray::fromRawData(reinterpret_cast<const char *>(map), file.size()),
                                               mac ? MachO::hostCpus() : QList<quint32>{MachO::kCpuArm64}, &ignored, &platform)
                           : MachO::Encryption::Unknown;
    if (state == MachO::Encryption::Encrypted) return "It is protected by FairPlay (its executable is marked as encrypted), so Darling cannot run it.";
    if (state == MachO::Encryption::NoCode && mac) return "It has no code for this computer's processor, so Darling cannot run it.";
    if (state != MachO::Encryption::None) return "Whether it is protected by FairPlay could not be checked, so it is not started.";
    if (!mac) return "iPhone and iPad apps are not supported yet.";
    if (platform == MachO::Platform::Ios) return "It is made for iPhone or iPad, not for the Mac, so Darling cannot run it.";
    if (platform == MachO::Platform::Other) return "It is not made for the Mac, so Darling cannot run it.";
    return {};
}

QString install(const IpaImport::Options &options, const std::atomic_bool &cancelled, QString *reason) {
    const bool mac = options.kind == StoreSearch::Kind::Mac;
    // Gone however this ends.
    const auto dropIpa = qScopeGuard([&] { QFile::remove(options.ipa); });
    const QString prefix = QFileInfo(options.prefix).canonicalFilePath();
    if (prefix.isEmpty() || prefix == "/" || !QFileInfo(prefix).isDir()) return "Select an existing prefix directory";
    // Beside the prefix, not in it: the prefix may be a running guest's view while this unpacks.
    const QString parent = QFileInfo(prefix).path();
    if (QStorageInfo(parent).rootPath() != QStorageInfo(prefix).rootPath())
        return "Cannot unpack beside " + prefix + ": the prefix is a filesystem of its own.";
    SafeFs::removeStale(parent, ".ipaimport-");
    QTemporaryDir staging(parent + "/.ipaimport-XXXXXX"); // 0700
    const QString script = staging.filePath("app-unpack.py"), out = staging.filePath("out");
    if (!staging.isValid() || !QDir().mkdir(out) || !QFile::copy(":/launcher/ipa/app-unpack.py", script))
        return "Cannot make a staging folder in " + parent;

    QProcess python;
    const auto stopPython = qScopeGuard([&] { if (python.state() != QProcess::NotRunning) { python.kill(); python.waitForFinished(-1); } });
    python.start("/usr/bin/python3", {"-I", "-X", "utf8", script, mac ? "pkg" : "ipa", options.ipa, out});
    if (!python.waitForStarted()) return "Cannot start /usr/bin/python3.";
    while (!python.canReadLine() && python.state() != QProcess::NotRunning && !cancelled) python.waitForReadyRead(100);
    if (cancelled) return kCancelled;
    const QString line = QString::fromUtf8(python.readLine()).trimmed(); // empty after a refusal
    const QString app = line.section(' ', 1);
    if (!app.isEmpty()) {
        // Refused here, nothing is unpacked. installBundle asks again under the lock.
        QString refusal;
        if (!LauncherCore::checkInstall(prefix, options.runtimeTree, app, &refusal)) return refusal;
        // Unpacked here, then copied into the prefix.
        const qint64 needed = 2 * line.section(' ', 0, 0).toLongLong();
        const QString why = options.diskCheck ? options.diskCheck(parent, needed) : DiskFloor::error(parent, needed);
        if (!why.isEmpty()) return why;
        python.write("go\n");
        python.closeWriteChannel();
    }
    while (python.state() != QProcess::NotRunning && !cancelled) python.waitForFinished(100);
    if (cancelled) return kCancelled;
    if (app.isEmpty() || python.exitStatus() != QProcess::NormalExit || python.exitCode() != 0) {
        const QString why = QString::fromUtf8(python.readAllStandardError().left(300)).trimmed();
        return why.isEmpty() ? QString("Cannot unpack the %1.").arg(mac ? ".pkg" : ".ipa") : why;
    }
    if (!QFile::remove(options.ipa)) return "Cannot delete " + options.ipa + ", so nothing was installed.";

    // An iPhone or iPad bundle is flat; a Mac bundle has everything in Contents.
    const QString relative = "Payload/" + app, contents = out + '/' + relative + (mac ? "/Contents" : "");
    const QString plist = contents + "/Info.plist";
    if (QFileInfo(plist).size() > 8 << 20) return "The app's Info.plist is too large.";
    const QString executable = LauncherCore::declaredExecutable(plist);
    if (executable.isEmpty()) return "Bundle has no valid CFBundleExecutable";
    const QString binary = contents + (mac ? "/MacOS/" : "/") + executable;
    if (!QFileInfo(binary).isFile()) return "Bundle executable is missing";
    const QString name = LauncherCore::appPreview(out, relative).name;
    const QString blocked = blockReason(binary, mac);
    *reason = blocked;

    QJsonObject record{{"name", name}, {"bundle", "Applications/" + app}, {"executable", executable},
                       {"source", relative}, {"chain", QJsonArray{}}, {"origin", "app-store"}};
    if (!blocked.isEmpty()) record.insert("blocked", blocked); // the key alone blocks
    if (options.unpacked) options.unpacked();
    QString error;
    // Recorded before the app gets its name, so it is never there without its "blocked".
    if (!LauncherCore::installBundle(out, prefix, options.runtimeTree, relative, nullptr, &error,
                                     [&] { return cancelled.load(); },
                                     [&](QString *why) { return LauncherCore::recordApps(prefix, {record}, why); }))
        return error;
    return {};
}
}

namespace IpaImport {
Importer::Importer(const Options &o, QObject *parent) : QObject(parent), options(o) {
    initIpaResources();
    connect(&watcher, &QFutureWatcher<QString>::finished, this, [this] { emit finished(watcher.result()); });
}

Importer::~Importer() {
    cancel();
    watcher.waitForFinished();
}

void Importer::start() {
    watcher.setFuture(QtConcurrent::run([this] { return install(options, cancelled, &reason); }));
}
}
