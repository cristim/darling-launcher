// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixstate.h"
#include "core.h"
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

namespace PrefixState {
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
    const int fd = ::open(QFile::encodeName(prefix + "/.init.pid").constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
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
    SafeFs::Fd lock(SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, error));
    if (lock.fd < 0) return -1;
    QString why;
    if (prefixRunning(prefix, procFs, &why)) {
        LauncherCore::fail(error, "Refusing to change " + what + " while the prefix may be running: " + why
                                      + ". Stop everything in it first (darling shutdown with DPREFIX set to it).");
        return -1;
    }
    return lock.release();
}

QStringList prefixProcesses(const QString &prefix, const ProcFs &procFs) {
    auto slurp = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.read(4096) : QByteArray();
    };
    const qint64 init = slurp(prefix + "/.init.pid").trimmed().toLongLong();
    if (init <= 0) return {};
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
        if (!command.isEmpty()) result << QString::number(queue[i]) + " " + QString::fromLocal8Bit(command.left(120));
        queue += children.value(queue[i]);
    }
    return result;
}
}
