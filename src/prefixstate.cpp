// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixstate.h"
#include "core.h"
#include "prefixgate.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
// .init.pid is guest-writable: never follow a link and never block on a FIFO planted there.
int openPidFile(const QString &prefix) {
    return ::open(QFile::encodeName(prefix + "/.init.pid").constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
}
QByteArray slurp(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(4096) : QByteArray();
}
using PrefixState::ProcFs;
bool startingDarling(const QString &prefix, const ProcFs &procFs, QString *why) {
    auto running = [&](const QString &reason) { if (why) *why = reason; return true; };
    const QDir proc(procFs.procRoot);
    if (!proc.isReadable()) return running("cannot list the running processes");
    for (const QString &name : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (name.toLongLong() <= 0) continue;
        const QString dir = procFs.procRoot + "/" + name;
        if (slurp(dir + "/comm").trimmed() != "darling") continue;
        // A setuid darling's /proc folder belongs to root; status still tells who started it.
        const QByteArray status = slurp(dir + "/status");
        const int uid = status.indexOf("\nUid:");
        if (uid >= 0 && status.mid(uid + 5).trimmed().split('\t').first().toUInt() != ::getuid()) continue;
        QFile file(dir + "/environ");
        if (!file.open(QIODevice::ReadOnly)) {
            if (!QFileInfo::exists(dir)) continue; // it ended meanwhile
            return running("cannot read the environment of darling process " + name);
        }
        QString target = QDir::homePath() + "/.darling"; // darling's default without DPREFIX
        for (const QByteArray &variable : file.readAll().split('\0'))
            if (variable.startsWith("DPREFIX=") && variable.size() > 8) target = QFile::decodeName(variable.mid(8));
        if (!QDir::isAbsolutePath(target) || PrefixState::samePrefix(prefix, target))
            return running("darling process " + name + " is starting or using this prefix");
    }
    return false;
}
}

namespace PrefixState {
ProcFs &systemProcFs() {
    static ProcFs procFs;
    return procFs;
}

bool socketMayBeLive(const QString &socketPath) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    // Current darlingserver refuses a longer path; older ones cut it to what fits and bind that. Probing the cut
    // path finds those, and finds nothing where no server could have started.
    const QByteArray path = QFile::encodeName(socketPath).left(sizeof(addr.sun_path) - 1);
    memcpy(addr.sun_path, path.constData(), path.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return true;
    const int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    const int err = errno;
    ::close(fd);
    return !(rc != 0 && (err == ENOENT || err == ECONNREFUSED));
}

bool prefixRunning(const QString &prefix, const ProcFs &procFs, QString *why) {
    auto running = [&](const QString &reason) { if (why) *why = reason; return true; };
    const int fd = openPidFile(prefix);
    if (fd < 0 && errno != ENOENT) return running("cannot open .init.pid");
    if (fd >= 0) {
        char buf[34]{};
        const ssize_t n = ::read(fd, buf, 33);
        ::close(fd);
        if (n > 32) return running(".init.pid is too large to be a pid file");
        bool ok = false;
        const long pid = n > 0 ? QByteArray(buf, int(n)).trimmed().toLong(&ok) : 0;
        if (!ok || pid <= 0) return running(".init.pid does not hold a pid");
        const QByteArray proc = QFile::encodeName(procFs.procRoot + "/" + QString::number(pid));
        struct stat st;
        if (::lstat(proc.constData(), &st) != 0) {
            if (errno != ENOENT) return running("cannot inspect the /proc entry for the pid");
        } else {
            char target[4096];
            const ssize_t len = ::readlink((proc + "/exe").constData(), target, sizeof(target) - 1);
            if (len >= 0 && QFileInfo(QString::fromLocal8Bit(target, int(len))).fileName() == "darlingserver")
                return running("darlingserver is running for this prefix");
            return running("pid file names a process that is not a readable darlingserver (not treated as stale)");
        }
    }
    if (procFs.socketMayBeLive(prefix + "/.darlingserver.sock")) return running("darlingserver socket is live or unprobeable");
    return false;
}

int lockStopped(const QString &prefix, const QString &what, QString *error, const ProcFs &procFs) {
    bool busy = false;
    SafeFs::Fd lock(SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, error, &busy));
    if (lock.fd < 0) {
        // Only starts share the lock, so a shared hold getting through means one of those is in the way.
        if (busy && SafeFs::Fd(SafeFs::lockFileShared(prefix, ".darling-launcher/lock", 0755, nullptr)).fd >= 0)
            LauncherCore::fail(error, "An app is being started in this prefix. Try again once it is up or has ended.");
        return -1;
    }
    // Under the lock, so no update can add one meanwhile.
    if (const QString journal = PrefixGate::openJournal(prefix); !journal.isEmpty()) {
        LauncherCore::fail(error, "Refusing to change " + what + ": " + prefix + "/" + journal
                                      + " shows an update of this prefix that did not finish, or cannot be read.");
        return -1;
    }
    QString why;
    if (prefixRunning(prefix, procFs, &why)) {
        LauncherCore::fail(error, "Refusing to change " + what + " while the prefix may be running: " + why
                                      + ". Stop everything in it first (darling shutdown with DPREFIX set to it).");
        return -1;
    }
    return lock.release();
}

bool stillStopped(const QString &prefix, QString *error, const ProcFs &procFs) {
    QString why;
    if (!prefixRunning(prefix, procFs, &why)) return true;
    return LauncherCore::fail(error, "The import stopped because something started in the prefix while it was writing: " + why
                                         + ". Stop the prefix and import again.");
}

bool initialized(const QString &prefix) { return QFileInfo(prefix + "/private/etc").isDir(); }

bool samePrefix(const QString &a, const QString &b) {
    if (QDir::cleanPath(a) == QDir::cleanPath(b)) return true;
    const QString real = QFileInfo(a).canonicalFilePath();
    return !real.isEmpty() && QFileInfo(b).canonicalFilePath() == real;
}

qint64 serverPid(const QString &prefix, const ProcFs &procFs) {
    const int fd = openPidFile(prefix);
    if (fd < 0) return 0;
    char buf[33]{};
    const ssize_t n = ::read(fd, buf, 32);
    ::close(fd);
    const qint64 init = n > 0 ? QByteArray(buf, int(n)).trimmed().toLongLong() : 0;
    if (init <= 0) return 0;
    const QString initDir = procFs.procRoot + "/" + QString::number(init);
    // A reused pid is not the server. exe may be unreadable for the real one, comm never is.
    const QString exe = QFileInfo(QFile::symLinkTarget(initDir + "/exe")).fileName();
    return (exe.isEmpty() ? QString::fromLocal8Bit(slurp(initDir + "/comm").trimmed()) : exe) == "darlingserver" ? init : 0;
}

bool runningOrStarting(const QString &prefix, const ProcFs &procFs, QString *why) {
    // Both orders: a darling may appear, or bring its server up and end, while the server is being looked for.
    return startingDarling(prefix, procFs, why) || prefixRunning(prefix, procFs, why) || startingDarling(prefix, procFs, why);
}

QStringList prefixProcesses(const QString &prefix, const ProcFs &procFs) {
    const qint64 init = serverPid(prefix, procFs);
    if (!init) return {};
    QHash<qint64, QList<qint64>> children;
    for (const QString &name : QDir(procFs.procRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool isPid = false;
        const qint64 pid = name.toLongLong(&isPid);
        if (!isPid) continue;
        const QByteArray stat = slurp(procFs.procRoot + "/" + name + "/stat");
        const auto fields = stat.mid(stat.lastIndexOf(')') + 2).split(' '); // state, ppid, ... after "pid (comm)"
        if (fields.size() > 1) children[fields[1].toLongLong()] << pid;
    }
    QStringList result;
    QList<qint64> queue{init};
    for (int i = 0; i < queue.size() && queue.size() < 10000; ++i) {
        const QString dir = procFs.procRoot + "/" + QString::number(queue[i]);
        QByteArray command = slurp(dir + "/cmdline").replace('\0', ' ').trimmed();
        if (command.isEmpty()) command = slurp(dir + "/comm").trimmed();
        QString text = QString::fromLocal8Bit(command.left(120)); // chosen by the guest
        text.removeIf([](QChar c) { return !c.isPrint(); });
        if (!text.isEmpty()) result << QString::number(queue[i]) + " " + text;
        queue += children.value(queue[i]);
    }
    return result;
}
}
