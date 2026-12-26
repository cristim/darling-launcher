// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ipatoolinstall.h"
#include "ipatoolrun.h"
#include <QSet>
#include <algorithm>

// The App Store account as ipatool sees it, and the tool itself. No widgets.
// Nothing about the account and no message of the tool goes into the log.
struct StoreOptions {
    QString dataRoot, prefix, runtimeTree; // the last two: where an app is installed
    IpaTool::Runner::Options runner;       // tool empty: the one below dataRoot
    // For tests:
    IpaToolInstall::Options fetch;         // its dataRoot is replaced by the one above
    StoreSearch::Client::Options store;
    IpaTool::KeyringCheck keyring;         // empty: the Secret Service of the session
    QString terminal = "xdg-terminal-exec";
    std::function<QString(const QString &path, qint64 needed)> diskCheck; // empty: DiskFloor
    std::function<void()> unpacked;        // see IpaImport
};
class StoreAccount : public QObject {
    Q_OBJECT
public:
    enum class State { Unknown, ToolMissing, NoKeyring, NotSignedIn, SignedIn, Error };
    enum class Ownership { Owned, NotOwned, Unknown };

    explicit StoreAccount(const StoreOptions &options, QObject *parent = nullptr);
    // One operation at a time: while busy() the three calls below do nothing.
    bool busy() const { return operation != Operation::None || held; }
    State state() const { return current; }
    QString email() const { return address; } // shown, never logged
    QString message() const { return note; }  // why the account is not ready, or the last step failed
    QString tool() const { return options.runner.tool; }
    // Whether the iPad, Mac and iPhone lists were all read to their end.
    bool ownedListComplete() const { return std::all_of(std::begin(complete), std::end(complete), [](bool read) { return read; }); }
    // One ID is one licence: an app in any list is owned, and counts as not owned only when every list is complete.
    Ownership ownership(const StoreSearch::App &app) const;
    // Why this app cannot be installed; empty: it can, after a purchase when it is NotOwned.
    QString whyNot(const StoreSearch::App &app) const;

    void fetchTool(); // then check()
    void check();     // the tool, the account and every page of the owned apps
    void signIn();    // opens the terminal; check() tells later how it went
    void cancel();    // of those three

    // For the install, which uses the tool too: held keeps the calls above away.
    void hold(bool on);
    void purchased(const StoreSearch::App &app);
    // It may or may not have gone through: no app counts as not owned until check().
    void purchaseUnknown();
    void failed(const IpaTool::Reply &reply); // what a failed call says about the account

signals:
    void changed();

private:
    enum class Operation { None, Fetch, Check, SignIn };
    void readPage(int number);
    void run(const IpaTool::Command &command);
    void answered(const IpaTool::Reply &reply);
    void done();

    StoreOptions options;
    IpaTool::Runner runner;
    std::unique_ptr<IpaToolInstall::Installer> installer;
    QObject *signingIn = nullptr; // gone: the keyring's answer is dropped
    Operation operation = Operation::None;
    bool held = false;
    State current = State::Unknown;
    QString address, note;
    static constexpr int kLists = 3; // one for each StoreSearch::Platform, read in their order
    QSet<qint64> owned[kLists];
    bool complete[kLists] = {};
    int list = 0, page = 0; // of the owned apps; page 0: asking who is signed in
};
