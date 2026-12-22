// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QDate>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <functional>

// Installed nightlies: <data>/runtimes/<id>/ with nightly-receipt.json inside. procRoot arguments are for tests.
namespace NightlyStore {
constexpr int kLimit = 3;
enum class Running { No, Yes, Unknown };
// What keeps a nightly from being removed: the saved choice, or a prefix that records it.
enum class Hold { None, Selected, Recorded, Unknown };
struct Installed {
    QString id, sha;
    QDate date;
    qint64 bytes = -1; // unpacked size from the receipt, not disk usage; -1 when it records none
    Hold hold = Hold::Unknown;
    Running running = Running::Unknown;
};
// The ids of the installed nightlies, without the size and use that installed() works out for each.
QStringList ids(const QString &dataRoot);
QList<Installed> installed(const QString &dataRoot, const QString &procRoot = QStringLiteral("/proc"));
// The installer's preflight: empty while another nightly may be installed, else a refusal naming what can be removed.
QString limitError(const QString &dataRoot, const QString &procRoot = QStringLiteral("/proc"));
// The installer's last step instead of a rename: under one lock it checks the limit again and moves the finished
// staging folder to <data>/runtimes/<id>. Empty on success.
QString publish(const QString &dataRoot, const QString &staging, const QString &id, const QString &procRoot = QStringLiteral("/proc"));
struct Hooks {
    std::function<void(const QString &trash)> afterRename; // test seam: a start between the checks and the rename
    std::function<void()> afterRestore{}; // test seam: the folder is back, its removal marker not yet gone
};
// Deletes runtimes/<id> only, never a prefix. Without `confirmed` nothing changes and *error says what would be deleted.
bool remove(const QString &dataRoot, const QString &id, bool confirmed, QString *report, QString *error,
            const QString &procRoot = QStringLiteral("/proc"), const Hooks &hooks = {});
// Finishes removals that were interrupted; call at start. Returns why something is left, or empty.
QString sweep(const QString &dataRoot, const QString &procRoot = QStringLiteral("/proc"));
}

// `darling-launcher nightly installed [--json]`; args follow the verb. TSV: id, date, sha, bytes, selected|recorded|unknown|-,
// running|unknown|-. --json and exit codes follow `nightly list`.
int nightlyInstalledVerb(const QStringList &args, QTextStream &out, QTextStream &err);
// `darling-launcher nightly remove <id> --yes [--json]`. Refused is exit code 3.
int nightlyRemoveVerb(const QStringList &args, QTextStream &out, QTextStream &err);
