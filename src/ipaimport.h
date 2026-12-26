// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "storesearch.h"
#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <atomic>
#include <functional>

// Installs the app of a downloaded .ipa or Mac .pkg into a prefix and records it in the catalog. An iPhone or iPad app is
// recorded as blocked: Darling cannot run one. A Mac app is blocked only when its code cannot run or be checked.
namespace IpaImport {
struct Options {
    QString ipa; // the downloaded .ipa or .pkg; holds the Apple ID e-mail: deleted as soon as it is unpacked, and on every failure and cancel
    QString prefix, runtimeTree;
    std::function<QString(const QString &path, qint64 needed)> diskCheck; // for tests; empty: DiskFloor
    std::function<void()> unpacked; // for tests: called before the copy into the prefix
    StoreSearch::Kind kind = StoreSearch::Kind::Ios;
};

// One import on a worker thread; finished() follows every start(), which is called once. Destroying it cancels.
class Importer : public QObject {
    Q_OBJECT
public:
    explicit Importer(const Options &options, QObject *parent = nullptr);
    ~Importer() override;
    void start();
    void cancel() { cancelled = true; }
    QString blocked() const { return reason; } // after finished(""): why the app is never started; empty: it may be
signals:
    void finished(const QString &error); // empty: installed
private:
    Options options;
    QString reason; // written by the worker before finished()
    std::atomic_bool cancelled{false};
    QFutureWatcher<QString> watcher;
};
}
