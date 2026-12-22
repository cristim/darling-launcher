// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QDate>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTextStream>

// Installed nightlies: <data>/runtimes/<id>/ with nightly-receipt.json inside. procRoot arguments are for tests.
namespace NightlyStore {
constexpr int kLimit = 3;
enum class Running { No, Yes, Unknown };
// What keeps a nightly from being removed: the saved choice, or a prefix that records it.
enum class Hold { None, Selected, Recorded, Unknown };
struct Installed {
    QString id, sha;
    QDate date;
    qint64 bytes = -1; // disk usage, -1 when the tree cannot be read
    Hold hold = Hold::Unknown;
    Running running = Running::Unknown;
};
QList<Installed> installed(const QString &dataRoot, const QString &procRoot = QStringLiteral("/proc"));
// The installer's preflight: empty while another nightly may be installed, else a refusal naming what can be removed.
QString limitError(const QString &dataRoot, const QString &procRoot = QStringLiteral("/proc"));
// The installer's last step instead of a rename: under one lock it checks the limit again and moves the finished
// staging folder to <data>/runtimes/<id>. Empty on success.
QString publish(const QString &dataRoot, const QString &staging, const QString &id, const QString &procRoot = QStringLiteral("/proc"));
}

// `darling-launcher nightly installed [--json]`; args follow the verb. TSV: id, date, sha, bytes, selected|recorded|unknown|-,
// running|unknown|-. --json and exit codes follow `nightly list`.
int nightlyInstalledVerb(const QStringList &args, QTextStream &out, QTextStream &err);
