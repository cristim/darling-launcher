// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "storesearch.h"
#include <QStringList>

// The calls of ipatool (the external program that talks to the store) and what it prints. No process is started here.
namespace IpaTool {
constexpr qsizetype kMaxOutputBytes = 4 << 20;
constexpr int kPageSize = 100; // of list-purchases
enum class Platform { IPhone, IPad, MacOS };
// Error is anything else. It may also mean that signing in again is needed: the tool prints Apple's own message when
// Apple sends one, and those texts cannot be listed.
enum class State { Ready, ToolMissing, NoKeyring, NotSignedIn, SignInAgain, Error };

// An argument list that only the functions below can make, so that their rules hold for everything that is run.
class Command {
public:
    enum class Type { None, AuthInfo, ListPurchases, Purchase, Download };
    Command() = default;
    Type type() const { return kind; }
    QStringList arguments() const { return args; }
    QString outputDir() const { return folder; } // of a download

    static Command authInfo();
    // The others fail with the reason and leave *out alone.
    static bool listPurchases(Platform platform, int page, Command *out, QString *error);
    // Only for a free app that the account does not own: price is that of the public lookup.
    static bool purchase(const StoreSearch::App &app, Platform platform, bool owned, Command *out, QString *error);
    // For an owned or a free app. outputDir is an existing folder.
    static bool download(const StoreSearch::App &app, Platform platform, bool owned, const QString &outputDir, Command *out,
                         QString *error);

private:
    Command(Type type, const QStringList &arguments);
    Type kind = Type::None;
    QStringList args;
    QString folder;
};

// An entry of list-purchases. It has no price on purpose: the tool prints 0 for paid apps.
struct Owned {
    qint64 id = 0;
    QString bundleId, name, version;
    QStringList platforms;
};

struct Reply {
    State state = State::Error;
    QString message;            // why, when not Ready; from the tool, so not for the log
    QString email, name;        // auth info; shown, never logged
    QList<Owned> apps;          // list-purchases
    int page = 0, totalCount = 0;
    bool alreadyOwned = false;  // purchase
    QString output;             // download: the file, below Command::outputDir()
};

// output is what the tool wrote to stdout.
Reply parse(const Command &command, const QByteArray &output, int exitCode);
}
