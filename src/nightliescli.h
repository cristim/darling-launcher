// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nightlies.h"
#include <QJsonObject>
#include <QStringList>
#include <QTextStream>

#define UNSIGNED_NOTICE "Nightlies are not signed: SHA256SUMS comes from the same bucket as the archives and only shows download damage, not tampering."
// The verbs' common end: with --json the `apps list` envelope, otherwise the message of a failure on err.
namespace NightlyCli {
int finish(bool json, int exitCode, const QString &code, const QString &message, const QJsonObject &data, QTextStream &out, QTextStream &err);
}
// `darling-launcher nightly <verb> ...`; args follow "nightly".
// list [--json] [--limit N]: N newest builds, default 20.
// TSV per build: id, too-old|complete|incomplete, bytes of the usable files, modified (UTC) or "-", missing files or "-".
// Text and usage say that nightlies are unsigned (the listing note goes to err); --json data has "signed": false.
// --json follows `apps list`: {"ok", "exitCode", "data": {"builds", "signed", "unrecognised"}} or {"ok", "exitCode", "error": {"code", "message"}}.
// Each build keeps the reasons for unusable files in "problems".
// Exit codes: 0 ok, 2 usage, 3 the listing is unavailable, 4 output not written. `--help` or `-h` prints the usage and returns 0.
// Creates a QCoreApplication, which networking needs, unless one exists.
int nightliesMain(const QStringList &args, QTextStream &out, QTextStream &err);
// The same against another bucket, for tests only.
int nightliesMainAt(const QUrl &baseUrl, const QStringList &args, QTextStream &out, QTextStream &err);
