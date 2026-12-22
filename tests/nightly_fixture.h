// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nightlyruntime.h"
#include <QDir>
#include <QFile>
#include <QSemaphore>
#include <QThreadPool>

// A fake installed nightly below $HOME. bin/darling is a script that runs <body> after logging its call to $DPREFIX.calls.
inline const char *const kNightlyId = "nightly-20261221-0123456789";
inline const char *const kStatusOk =
    R"({"mode":{"selected":"rootless"},"host":{"userns_allowed":true},"prefix":{"error":null,"state":"empty"},"image":{"exists":true},"container":{"running":false},"warnings":[]})";

inline bool writeFile(const QString &path, const QByteArray &data, bool executable = false) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) return false;
    file.close();
    return !executable || file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}
inline QByteArray fakeDarling(const QByteArray &body, const QByteArray &status = kStatusOk) {
    // The comment stands for the string that only a launcher with `status` holds.
    return "#!/bin/sh\n# userns_allowed\nprintf '%s rootless=%s nonroot=%s\\n' \"$1\" \"${DARLING_ROOTLESS-unset}\" \"${DARLING_NONROOT-unset}\" >> \"$DPREFIX.calls\"\n"
           "if [ \"$1\" = status ]; then echo '" + status + "'; exit 0; fi\n" + body + "\n";
}
// Returns the launcher path of the new nightly.
inline QString makeNightly(const QByteArray &script, const QString &nightlyId = kNightlyId) {
    const QString dir = QDir::homePath() + "/.darling-launcher/runtimes/" + nightlyId;
    QDir().mkpath(dir + "/opt/darling/libexec/darling/private/etc");
    writeFile(dir + "/nightly-receipt.json", ("{\"date\":\"" + nightlyId.section('-', 1, 1) + "\",\"commit\":\"" + nightlyId.section('-', 2) + "\"}").toUtf8());
    writeFile(dir + "/opt/darling/bin/darlingserver", "#!/bin/sh\n", true);
    writeFile(NightlyRuntime::launcherPath(dir), script, true);
    return NightlyRuntime::launcherPath(dir);
}

// Holds the only worker thread, so that a preflight stays queued until release().
struct HeldWorkers {
    QSemaphore gate;
    const int threads = QThreadPool::globalInstance()->maxThreadCount();
    bool held = true;
    HeldWorkers() {
        QThreadPool::globalInstance()->waitForDone();
        QThreadPool::globalInstance()->setMaxThreadCount(1);
        QThreadPool::globalInstance()->start([this] { gate.acquire(); });
    }
    void release() {
        if (!held) return;
        held = false;
        gate.release();
        QThreadPool::globalInstance()->waitForDone();
        QThreadPool::globalInstance()->setMaxThreadCount(threads);
    }
    ~HeldWorkers() { release(); }
};
