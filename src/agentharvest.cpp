// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentharvest.h"
#include "core.h"
#include "safefs.h"
#include <QFile>
#include <QFileInfo>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using LauncherCore::fail;
using SafeFs::Fd;
}

namespace AgentHarvest {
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
