// SPDX-License-Identifier: GPL-3.0-or-later
#include "storesession.h"
#include "diskfloor.h"
#include "log.h"
#include "safefs.h"
#include <QFileInfo>
#include <QThreadPool>

namespace {
using IpaTool::Command;
const char *const kDownloads = ".store-download-";

// Beside the prefix, on its filesystem, where IpaImport unpacks too; empty when there is no usable prefix.
QString besidePrefix(const QString &prefix) {
    const QString path = QFileInfo(prefix).canonicalFilePath();
    return path.isEmpty() || path == "/" || !QFileInfo(path).isDir() ? QString() : QFileInfo(path).path();
}

// What a launcher that died left behind: a downloaded package holds the e-mail of the account. A folder younger than 24 hours
// stays, as it may belong to a launcher that is running.
void removeBeside(const QString &prefix) {
    const QString parent = besidePrefix(prefix);
    if (parent.isEmpty()) return;
    for (const char *name : {kDownloads, ".ipaimport-"}) SafeFs::removeStale(parent, name); // the second is IpaImport's
}
}

QString StoreSession::Result::text() const {
    if (stage == Stage::Done) // only a Mac app is installed without a block
        return blocked.isEmpty() ? "Installed. Double-click it among the imported apps to start it. It may not start in Darling, and "
                                   "apps that check for an App Store receipt quit."
                                 : "Installed, but it cannot be started: " + blocked;
    const QString during = stage == Stage::Lookup ? "looking up the app" : stage == Stage::Purchase ? "getting the app"
                           : stage == Stage::Download ? "downloading" : "installing";
    QString text = cancelled ? "Cancelled while " + during + "." : "Failed while " + during + ": " + error;
    if (acquired) text += " The app now belongs to your Apple account.";
    else if (stage == Stage::Purchase) text += " Whether the app was added to your Apple account is not known.";
    return text;
}

StoreSession::StoreSession(const StoreOptions &o, QObject *parent)
    : QObject(parent), options(o), store(o), runner([&] {
          IpaTool::Runner::Options r = o.runner;
          r.tool = store.tool();
          return r;
      }()), client(o.store) {
    connect(&runner, &IpaTool::Runner::finished, this, &StoreSession::answered);
    connect(&client, &StoreSearch::Client::finished, this, &StoreSession::looked);
    connect(&runner, &IpaTool::Runner::progress, this, [this](qint64 bytes) {
        // With no size from the store: unpacking and copying still need about three times what has arrived.
        // A Mac app's bytes include the decrypted copy, so once as much again is enough; the importer checks what it unpacks.
        const int times = app.kind == StoreSearch::Kind::Mac ? 1 : 3;
        if (const QString why = app.size ? QString() : noRoom(folder->path(), times * bytes); !why.isEmpty()) {
            runner.cancel(); // the tool is dead when this returns, so the folder can go
            return end(why);
        }
        // The store's size of a Mac app is not that of what the tool writes, so only the bytes are told.
        const bool mac = app.kind == StoreSearch::Kind::Mac;
        emit progress(bytes, mac ? 0 : app.size.value_or(0)); // last: a receiver may cancel, which removes the folder
    });
    removeBeside(options.prefix);
}

void StoreSession::removeLeftovers(const QStringList &prefixes) {
    QThreadPool::globalInstance()->start([prefixes] {
        for (const QString &prefix : prefixes) removeBeside(prefix);
    });
}

StoreSession::~StoreSession() {
    delete importer; // waits for its thread, which reads from the folder
}

QString StoreSession::noRoom(const QString &path, qint64 needed) const {
    return options.diskCheck ? options.diskCheck(path, needed) : DiskFloor::error(path, needed);
}

bool StoreSession::install(const StoreSearch::App &wanted, const QString &country, bool acquire, QString *error) {
    const auto refuse = [error](const QString &why) {
        *error = why;
        return false;
    };
    if (busy()) return refuse("Another operation is running.");
    if (const QString why = store.whyNot(wanted); !why.isEmpty()) return refuse(why);
    if (store.ownership(wanted) != StoreAccount::Ownership::Owned && !acquire) return refuse("This account does not own the app.");
    if (besidePrefix(options.prefix).isEmpty()) return refuse("Select an existing prefix first.");
    app = wanted;
    result = {};
    active = true;
    QString why;
    const bool sent = client.lookup(app.id, country, &why, StoreSearch::entityOf(app.platform));
    store.hold(true); // after the request, so that a cancel() from its signal finds something to cancel
    if (!sent) end(why);
    return true;
}

// The price and the size as they are now, right before anything is bought.
void StoreSession::looked(const QList<StoreSearch::App> &apps, const QString &error) {
    if (!error.isEmpty()) return end(error);
    const auto found = std::find_if(apps.begin(), apps.end(), [this](const StoreSearch::App &other) {
        return other.id == app.id && other.bundleId == app.bundleId && other.kind == app.kind && other.platform == app.platform;
    });
    if (found == apps.end()) return end("The store does not offer this app any more. Check the store country.");
    app = *found;
    const bool buy = store.ownership(app) != StoreAccount::Ownership::Owned;
    Command purchase;
    QString why;
    if (buy && !Command::purchase(app, false, &purchase, &why))
        return end("The price changed since the search, so nothing was bought. " + why);
    // Before the purchase: about four copies of the app exist at the worst moment, five of a Mac app.
    const int copies = app.kind == StoreSearch::Kind::Mac ? 5 : 4;
    if (why = noRoom(besidePrefix(options.prefix), copies * app.size.value_or(0)); !why.isEmpty()) return end(why);
    if (!buy) return download();
    result.stage = Stage::Purchase;
    IpaTool::Reply failure;
    if (!runner.start(purchase, &failure)) return answered(failure);
    emit stageChanged(); // after the start, here and below: a receiver may cancel
}

void StoreSession::answered(const IpaTool::Reply &reply) {
    if (reply.state != IpaTool::State::Ready) {
        if (reply.state != IpaTool::State::Error) store.failed(reply); // an Error is about the app, not the account
        return end(reply.message);
    }
    if (result.stage != Stage::Purchase) return import(reply.output);
    result.acquired = true;
    store.purchased(app);
    download();
}

void StoreSession::download() {
    result.stage = Stage::Download;
    folder = std::make_unique<QTemporaryDir>(besidePrefix(options.prefix) + '/' + kDownloads + "XXXXXX"); // 0700
    Command command;
    QString error;
    if (!folder->isValid()) return end("Cannot make a download folder beside the prefix.");
    if (!Command::download(app, true, folder->path(), &command, &error)) return end(error);
    IpaTool::Reply failure;
    if (!runner.start(command, &failure)) return answered(failure);
    emit stageChanged();
}

void StoreSession::import(const QString &package) {
    result.stage = Stage::Import;
    importer = new IpaImport::Importer({package, options.prefix, options.runtimeTree, options.diskCheck, options.unpacked, app.kind},
                                       this);
    connect(importer, &IpaImport::Importer::finished, this, [this](const QString &error) {
        if (error.isEmpty()) result = {Stage::Done, {}, false, result.acquired, importer->blocked()}; // too late to cancel
        std::exchange(importer, nullptr)->deleteLater();
        end(error);
    });
    importer->start();
    emit stageChanged();
}

void StoreSession::end(const QString &error) {
    folder.reset(); // removes it
    result.error = error;
    active = false;
    LauncherLog::write("store", QString("install ended at stage %1%2").arg(int(result.stage))
                                    .arg(result.cancelled ? ", cancelled" : error.isEmpty() ? "" : ", failed"));
    if (result.stage == Stage::Purchase && !result.acquired) store.purchaseUnknown();
    store.hold(false);
    emit finished(result); // last: a receiver may start again
}

void StoreSession::cancel() {
    if (!active) return store.cancel();
    result.cancelled = true;
    if (importer) return importer->cancel(); // its finished() ends this
    client.cancel();
    runner.cancel();
    end();
}
