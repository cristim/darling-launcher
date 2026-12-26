// SPDX-License-Identifier: GPL-3.0-or-later
#include "storeaccount.h"

namespace {
using IpaTool::Command;
using IpaTool::Platform;
constexpr int kMaxPages = 200;

// The lists, by their index, that speak of the licence for an app: iPhone and iPad share it.
QList<int> licenceLists(StoreSearch::Platform platform) {
    using P = StoreSearch::Platform;
    return platform == P::Mac ? QList<int>{int(P::Mac)} : QList<int>{int(P::IPad), int(P::IPhone)};
}

StoreOptions filled(StoreOptions options) {
    if (options.runner.tool.isEmpty()) options.runner.tool = IpaToolInstall::toolPath(options.dataRoot);
    if (!options.keyring) options.keyring = IpaTool::secretServiceCheck();
    options.fetch.dataRoot = options.dataRoot;
    return options;
}
}

StoreAccount::StoreAccount(const StoreOptions &o, QObject *parent) : QObject(parent), options(filled(o)), runner(options.runner) {
    connect(&runner, &IpaTool::Runner::finished, this, &StoreAccount::answered);
}

StoreAccount::Ownership StoreAccount::ownership(const StoreSearch::App &app) const {
    bool whole = true;
    for (const int i : licenceLists(app.platform)) {
        if (owned[i].contains(app.id)) return Ownership::Owned;
        whole = whole && complete[i];
    }
    return whole ? Ownership::NotOwned : Ownership::Unknown;
}

QStringList StoreAccount::incompleteLists() const {
    const char *const names[kLists] = {"iPad", "Mac", "iPhone"};
    QStringList missing;
    for (int i = 0; i < kLists; ++i)
        if (!complete[i]) missing << names[i];
    return missing;
}

QString StoreAccount::whyNot(const StoreSearch::App &app) const {
    Command ignored;
    QString why;
    if (current != State::SignedIn) return "Sign in first.";
    if (ownership(app) == Ownership::Owned) return {};
    if (ownership(app) == Ownership::Unknown)
        return "The list of your apps could not be read completely, so it is not known whether you own this one. Nothing is bought.";
    Command::purchase(app, false, &ignored, &why);
    return why;
}

void StoreAccount::fetchTool() {
    if (busy()) return;
    operation = Operation::Fetch;
    note.clear();
    installer = std::make_unique<IpaToolInstall::Installer>(options.fetch);
    const auto fetched = [this](const QString &error) {
        installer.release()->deleteLater(); // this may run inside its signal
        operation = Operation::None;
        if (error.isEmpty()) return check();
        note = error;
        emit changed();
    };
    connect(installer.get(), &IpaToolInstall::Installer::finished, this, fetched);
    QString error;
    if (!installer->start(&error)) return fetched(error);
    emit changed();
}

void StoreAccount::check() {
    if (busy()) return;
    operation = Operation::Check;
    current = State::Unknown;
    address.clear();
    note.clear();
    for (int i = 0; i < kLists; ++i) {
        owned[i].clear();
        complete[i] = false;
    }
    list = page = 0;
    emit changed();
    run(Command::authInfo());
}

void StoreAccount::signIn() {
    if (busy()) return;
    operation = Operation::SignIn;
    note.clear();
    signingIn = new QObject(this);
    emit changed();
    if (operation != Operation::SignIn) return; // cancelled by a receiver of changed()
    const auto noKeyring = std::make_shared<bool>(false);
    const IpaTool::KeyringCheck keyring = [this, noKeyring](QObject *context, std::function<void(const QString &)> answer) {
        options.keyring(context, [noKeyring, answer](const QString &error) {
            *noKeyring = !error.isEmpty();
            answer(error);
        });
    };
    IpaTool::signIn(tool(), keyring, signingIn, [this, noKeyring](const QString &error) {
        note = error;
        if (!error.isEmpty()) current = *noKeyring ? State::NoKeyring : State::Error;
        else if (current == State::NoKeyring) current = State::NotSignedIn; // there is one now
        done();
    }, options.terminal);
}

void StoreAccount::cancel() {
    if (operation == Operation::None) return;
    runner.cancel();
    installer.reset();
    delete std::exchange(signingIn, nullptr); // now, so that an answer already queued cannot open the terminal
    done();
}

void StoreAccount::hold(bool on) {
    held = on;
    emit changed();
}

void StoreAccount::purchased(const StoreSearch::App &app) { owned[int(app.platform)].insert(app.id); }
void StoreAccount::purchaseUnknown(const StoreSearch::App &app) {
    for (const int i : licenceLists(app.platform)) complete[i] = false;
}

void StoreAccount::failed(const IpaTool::Reply &reply) {
    using Tool = IpaTool::State;
    // The state says these two in full; what the tool adds is about its keyring.
    note = reply.state == Tool::ToolMissing || reply.state == Tool::NotSignedIn ? QString() : reply.message;
    current = reply.state == Tool::ToolMissing ? State::ToolMissing : reply.state == Tool::NoKeyring ? State::NoKeyring
              : reply.state == Tool::NotSignedIn || reply.state == Tool::SignInAgain ? State::NotSignedIn : State::Error;
}

void StoreAccount::done() {
    if (signingIn) std::exchange(signingIn, nullptr)->deleteLater();
    operation = Operation::None;
    emit changed();
}

void StoreAccount::run(const Command &command) {
    IpaTool::Reply failure;
    if (!runner.start(command, &failure)) answered(failure);
}

void StoreAccount::answered(const IpaTool::Reply &reply) {
    if (reply.state != IpaTool::State::Ready) {
        // A list that stops with an unnamed error leaves the account signed in and itself incomplete; the others are
        // still read.
        if (page == 0 || reply.state != IpaTool::State::Error) {
            failed(reply);
            return done();
        }
        note = reply.message;
    } else if (page == 0) {
        current = State::SignedIn;
        address = reply.email;
    } else {
        for (const IpaTool::Owned &entry : reply.apps) owned[list].insert(entry.id);
        const bool last = page * IpaTool::kPageSize >= reply.totalCount;
        if (last) complete[list] = reply.totalCount > 0 || reply.apps.isEmpty();
        if (!last && !reply.apps.isEmpty() && page < kMaxPages) return readPage(page + 1);
    }
    if (page > 0 && ++list == kLists) return done();
    readPage(1);
}

void StoreAccount::readPage(int number) {
    page = number;
    Command next;
    QString error;
    if (!Command::listPurchases(Platform(list), page, &next, &error)) return done();
    run(next);
}
