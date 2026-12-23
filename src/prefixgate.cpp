// SPDX-License-Identifier: GPL-3.0-or-later
#include "prefixgate.h"
#include "core.h"
#include "prefixstate.h"
#include "safefs.h"
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace PrefixGate {
QString openJournal(const QString &prefix) {
    // One component at a time without following links: a dangling or redirected folder is not "no journal".
    SafeFs::Fd dir(::open(QFile::encodeName(prefix).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir.fd < 0) return errno == ENOENT ? QString() : QStringLiteral(".");
    QString updates;
    for (const char *part : {".darling-launcher", "updates"}) {
        updates += (updates.isEmpty() ? "" : "/") + QString(part);
        const int next = ::openat(dir.fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) return errno == ENOENT ? QString() : updates;
        ::close(dir.fd);
        dir.fd = next;
    }
    QList<QByteArray> names;
    if (!SafeFs::listDir(dir.fd, &names)) return updates;
    for (const QByteArray &name : names) {
        struct stat st;
        if (::fstatat(dir.fd, name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) return updates;
        if (S_ISREG(st.st_mode)) continue; // a stray file such as .DS_Store
        if (!SafeFs::roundTrips(name)) return updates + "/" + SafeFs::printableName(name);
        const QString journal = updates + "/" + QString::fromUtf8(name) + "/journal.json";
        QByteArray json; bool exists = false; QString why;
        // No symlink is followed below the prefix, so a planted one reads as unreadable.
        if (!SafeFs::readFile(prefix, journal, 16 << 20, &json, &exists, &why)) return journal;
        if (!exists) continue; // the journal is written before anything is moved
        const QString state = QJsonDocument::fromJson(json).object().value("state").toString();
        if (state != "committed" && state != "rolled-back") return journal;
    }
    return {};
}

QString unfinishedUpdate(const QString &prefix, const QString &journal) {
    return prefix + "/" + journal + " shows an update of this prefix that did not finish, or cannot be read, so its system files may be "
           "half old and half new. This version of the launcher cannot finish or undo an update.";
}

Start::~Start() { unlock(); }

bool Start::open(const QString &path, QString *error) {
    unlock();
    prefix = path;
    const QString lock = ".darling-launcher/lock";
    const QFileInfo existing(prefix + "/" + lock);
    // Darling refuses to initialize a folder that holds anything.
    if (PrefixState::initialized(prefix) || existing.exists() || existing.isSymLink()) {
        QString why; bool busy = false;
        fd = SafeFs::lockFileShared(prefix, lock, 0755, &why, &busy);
        if (fd < 0) return LauncherCore::fail(error, busy ? "Nothing was started, because the launcher is changing this prefix: " + why + ". Try again when it has finished."
                                                          : "Nothing was started: the lock " + prefix + "/" + lock + " cannot be used. " + why);
    }
    const QString journal = openJournal(prefix); // under the lock, so no writer can add one meanwhile
    if (journal.isEmpty()) return true;
    unlock();
    return LauncherCore::fail(error, "Nothing was started: " + unfinishedUpdate(prefix, journal));
}

void Start::releaseIfServerSeen() {
    if (held() && PrefixState::serverPid(prefix)) unlock();
}

void Start::unlock() {
    if (fd >= 0) ::close(fd);
    fd = -1;
    if (timer) killTimer(timer);
    timer = 0;
}

void Start::follow(QProcess *process) {
    setParent(process);
    if (!held()) return;
    connect(process, &QProcess::finished, this, [this] { unlock(); });
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) { if (error == QProcess::FailedToStart) unlock(); });
    timer = startTimer(100);
}
}
