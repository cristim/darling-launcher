// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <atomic>
#include <functional>

// Installs the app of a downloaded .ipa into a prefix and records it in the catalog as blocked: Darling cannot run one.
namespace IpaImport {
struct Options {
    QString ipa; // holds the Apple ID e-mail: deleted as soon as it is unpacked, and on every failure and cancel
    QString prefix, runtimeTree;
    std::function<QString(const QString &path, qint64 needed)> diskCheck; // for tests; empty: DiskFloor
    std::function<void()> unpacked; // for tests: called before the copy into the prefix
};

// One import on a worker thread; finished() follows every start(), which is called once. Destroying it cancels.
class Importer : public QObject {
    Q_OBJECT
public:
    explicit Importer(const Options &options, QObject *parent = nullptr);
    ~Importer() override;
    void start();
    void cancel() { cancelled = true; }
signals:
    void finished(const QString &error); // empty: installed
private:
    Options options;
    std::atomic_bool cancelled{false};
    QFutureWatcher<QString> watcher;
};
}
