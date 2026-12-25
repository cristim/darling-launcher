// SPDX-License-Identifier: GPL-3.0-or-later
#include "ipatool.h"
#include "core.h"
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace {
using LauncherCore::fail;
using IpaTool::Platform;

QString platformName(Platform platform) {
    return platform == Platform::MacOS ? "macos" : platform == Platform::IPad ? "ipad" : "iphone";
}

// Why this app may not be bought or downloaded, else empty.
QString refusal(const StoreSearch::App &app, Platform platform, bool owned) {
    static const QRegularExpression bundle(R"(\A[A-Za-z0-9][A-Za-z0-9._-]{0,254}\z)");
    if (platform == Platform::MacOS || app.kind == StoreSearch::Kind::Mac)
        return "Mac apps are not downloaded: their packages would be decrypted, which the owner has not decided to allow.";
    if (app.id <= 0 || !bundle.match(app.bundleId).hasMatch()) return "The app's ID or bundle ID is not valid.";
    if (owned) return {};
    if (!app.price) return "The price of this app is unknown, and an unknown price is not free.";
    if (!app.isFree()) return "This app is not free. Paid apps are not bought here.";
    return {};
}

// Text of the tool, fit to be shown.
QString shown(QString text) {
    static const QRegularExpression control("[\\x00-\\x1f\\x7f]+");
    return text.left(500).replace(control, " ").trimmed();
}

IpaTool::State stateOf(const QString &error) {
    const auto has = [&](const char *part) { return error.contains(QLatin1String(part), Qt::CaseInsensitive); };
    // Asked only when there is no Secret Service but a stored file. With neither the tool "could not find" the account,
    // which is NotSignedIn here; signIn() checks the keyring itself.
    if (has("keychain passphrase is required")) return IpaTool::State::NoKeyring;
    if (has("could not be found in the keyring")) return IpaTool::State::NotSignedIn;
    if (has("auth code is required") || has("invalid credentials") || has("password token is expired"))
        return IpaTool::State::SignInAgain;
    return IpaTool::State::Error;
}
}

namespace IpaTool {
// Every call: no questions, JSON output. No password, code, passphrase, --verbose or --purchase is ever added.
Command::Command(Type type, const QStringList &arguments)
    : kind(type), args(arguments + QStringList{"--non-interactive", "--format", "json"}) {}

Command Command::authInfo() { return {Type::AuthInfo, {"auth", "info"}}; } // has no --platform

bool Command::listPurchases(Platform platform, int page, Command *out, QString *error) {
    if (page < 1) return fail(error, "The page number must be positive.");
    *out = {Type::ListPurchases, {"list-purchases", "--platform", platformName(platform), "--page", QString::number(page),
                                  "--max-results", QString::number(kPageSize)}};
    return true;
}

bool Command::purchase(const StoreSearch::App &app, Platform platform, bool owned, Command *out, QString *error) {
    if (const QString why = refusal(app, platform, owned); !why.isEmpty()) return fail(error, why);
    if (owned) return fail(error, "This account already owns the app; it is only downloaded.");
    // By bundle ID: with an ID alone the tool does not learn the price and cannot refuse a paid app itself.
    *out = {Type::Purchase, {"purchase", "-b", app.bundleId, "--platform", platformName(platform)}};
    return true;
}

bool Command::download(const StoreSearch::App &app, Platform platform, bool owned, const QString &outputDir, Command *out,
                       QString *error) {
    if (const QString why = refusal(app, platform, owned); !why.isEmpty()) return fail(error, why);
    if (!QDir::isAbsolutePath(outputDir) || !QDir(outputDir).exists()) return fail(error, "The download folder is missing.");
    const QString folder = QDir::cleanPath(outputDir);
    *out = {Type::Download, {"download", "-i", QString::number(app.id), "-b", app.bundleId, "--platform", platformName(platform),
                             "-o", folder}};
    out->folder = folder;
    return true;
}

Reply parse(const Command &command, const QByteArray &output, int exitCode) {
    Reply reply;
    if (output.size() > kMaxOutputBytes) {
        reply.message = "ipatool printed too much.";
        return reply;
    }
    QJsonObject result;
    QString error;
    for (const QByteArray &line : output.split('\n')) {
        const QJsonObject object = QJsonDocument::fromJson(line).object(); // empty for anything else
        if (object.value("error").isString()) error = object.value("error").toString();
        else if (command.type() == Command::Type::ListPurchases ? object.value("apps").isArray() : object.value("success").toBool())
            result = object;
    }
    if (!error.isEmpty()) {
        reply.state = stateOf(error);
        reply.message = shown(error);
        if (error.contains("app not found") || error.contains("purchasing paid apps is not supported"))
            reply.message += ". Check the store country.";
        return reply;
    }
    if (exitCode != 0 || result.isEmpty()) {
        reply.message = QString("ipatool gave no result (exit code %1).").arg(exitCode);
        return reply;
    }
    reply.email = shown(result.value("email").toString());
    reply.name = shown(result.value("name").toString());
    reply.alreadyOwned = result.value("alreadyOwned").toBool();
    reply.page = result.value("page").toInt();
    reply.totalCount = result.value("totalCount").toInt();
    for (const QJsonValue &value : result.value("apps").toArray()) {
        const QJsonObject entry = value.toObject();
        Owned app;
        app.id = entry.value("id").toInteger();
        app.bundleId = shown(entry.value("bundleID").toString());
        if (app.id <= 0 || app.bundleId.isEmpty()) continue;
        app.name = shown(entry.value("name").toString());
        app.version = shown(entry.value("version").toString());
        for (const QJsonValue &platform : entry.value("platforms").toArray()) app.platforms << shown(platform.toString());
        reply.apps << app;
    }
    if (command.type() == Command::Type::Download) {
        const QString file = QDir::cleanPath(result.value("output").toString());
        if (!file.startsWith(command.outputDir() + '/')) {
            reply.message = "ipatool names a file outside the download folder.";
            return reply;
        }
        reply.output = file;
    }
    reply.state = State::Ready;
    return reply;
}
}
