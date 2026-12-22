// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "appneeds.h"
#include "libraryimport.h"
#include <QMap>

// Brings what an app needs from the volume into its prefix, and only what the user agreed to by name for the executable
// with that sha256. What was agreed is kept outside the prefix, so it can be applied again once the volume is back.
namespace AppNeeds {
constexpr qint64 kMaxImportBytes = qint64(1) << 30; // per app, over all runs
constexpr int kMaxImportFrameworks = 16;
constexpr int kMaxAgreed = 256;

struct ApplyRequest {
    Request need;          // log may be empty: then only what was agreed before; volume may be empty: the stored one
    QString store;         // where the agreements are; needsStore()
    QStringList agree;     // "kind:name" tokens the user says yes to now
    QString executable;    // the sha256 the user saw them with; required with `agree`
    bool overLimit = false;
    ImportOptions options; // library imports; test seams
    std::function<qint64(const QString &dir)> freeBytes; // test seam; empty: the file system's answer
    QString mountedVolume; // used when need.volume is empty and no volume is stored
    bool listOnly = false; // copy and store nothing, not even what was agreed before
};
struct Offer {
    QString token;
    qint64 bytes;       // all that is written to disk, -1 when it cannot be told yet
    QString resources;  // the framework whose resources come with a library; empty: none
};
struct ApplyReport {
    Report report;          // as check(), after the imports; also status failed and over_limit
    QString executable;     // sha256
    QString volume;         // the one looked at; empty: none
    bool forgotten = false; // the executable changed: what was agreed before was dropped
    QList<Offer> offers;    // waiting for agreement
    QStringList agreed;     // agreed earlier or now
};

QString needsStore();
// False with a stable code when nothing could be done: the codes of check(), bad-store, not-asked, executable-changed,
// no-needs or prefix-running. An item that cannot be imported does not fail the call; its status says why.
bool apply(const ApplyRequest &request, ApplyReport *out, QString *code, QString *error);
}
