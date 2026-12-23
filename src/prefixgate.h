// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QObject>
#include <QString>

class QProcess;

// Keeps a start of a prefix and a change to it apart. A start holds <prefix>/.darling-launcher/lock shared, a writer
// holds it exclusive. An updater also writes .darling-launcher/updates/<stamp>/journal.json below the prefix, a JSON
// object; starts are refused until its "state" is "committed" or "rolled-back".
namespace PrefixGate {
// The first journal, relative to the prefix, that is unfinished or cannot be read, or the folder on the way to the
// journals that is a link or cannot be listed; empty when there is none.
QString openJournal(const QString &prefix);
// Why the prefix must be left alone; <journal> is what openJournal() gave.
QString unfinishedUpdate(const QString &prefix, const QString &journal);

// What one start of a prefix holds. Destroying it lets go.
class Start : public QObject {
public:
    ~Start() override;
    // False with *error when the prefix must not be started now. Nothing is created in an uninitialized prefix.
    bool open(const QString &prefix, QString *error);
    bool held() const { return fd >= 0; }
    void releaseIfServerSeen();
    void unlock();
    // For a process about to be started: <this>, which must be on the heap, becomes its child and lets go when the
    // prefix's server is seen or the process ends.
    void follow(QProcess *process);
protected:
    void timerEvent(QTimerEvent *) override { releaseIfServerSeen(); }
private:
    QString prefix;
    int fd = -1, timer = 0;
};
}
