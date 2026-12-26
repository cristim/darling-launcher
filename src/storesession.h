// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ipaimport.h"
#include "storeaccount.h"
#include <QTemporaryDir>

// The sequence behind the App Store window: the account, and getting one app into one prefix. No widgets.
// Of an install only the stage it ended at goes into the log.
class StoreSession : public QObject {
    Q_OBJECT
public:
    enum class Stage { Lookup, Purchase, Download, Import, Done };
    struct Result {
        Stage stage = Stage::Lookup; // where it ended
        QString error;
        bool cancelled = false;
        bool acquired = false;       // a purchase of this run went through
        QString blocked;             // why the installed app is never started; empty: it may be
        QString text() const;
    };

    explicit StoreSession(const StoreOptions &options, QObject *parent = nullptr);
    ~StoreSession() override;
    StoreAccount *account() { return &store; }
    bool busy() const { return active || store.busy(); }
    bool installing() const { return active; }
    Stage stage() const { return result.stage; }
    // acquire: the user confirmed that the app may be added to the account. false: nothing starts, *error says why.
    bool install(const StoreSearch::App &app, const QString &country, bool acquire, QString *error);
    void cancel(); // whatever runs; an import ends a little later, with finished()
    // For the start of the launcher: removes, on a worker thread, the download and unpack folders a crash left beside
    // these prefixes.
    static void removeLeftovers(const QStringList &prefixes);

signals:
    void stageChanged();
    void progress(qint64 bytes, qint64 total); // of the download; total 0: unknown
    void finished(const StoreSession::Result &result); // of every install() that returned true

private:
    void looked(const QList<StoreSearch::App> &apps, const QString &error);
    void answered(const IpaTool::Reply &reply);
    void download();
    void import(const QString &package);
    void end(const QString &error = {});
    QString noRoom(const QString &path, qint64 needed) const;

    StoreOptions options;
    StoreAccount store;
    std::unique_ptr<QTemporaryDir> folder; // of the download; declared before the tool that writes into it
    IpaTool::Runner runner;
    StoreSearch::Client client;
    IpaImport::Importer *importer = nullptr;
    bool active = false;
    StoreSearch::App app; // being installed; after the lookup, what the store says now
    Result result;
};
