// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nightlies.h"
#include <QStringList>
#include <QTextStream>

// `darling-launcher nightly <verb> ...`; args follow "nightly".
// list [--json] [--limit N]: N newest builds, default 20.
// TSV per build: id, complete|incomplete, bytes of the usable files, modified (UTC) or "-", missing files or "-".
// Text and usage say that nightlies are unsigned (the listing note goes to err); --json data has "signed": false.
// --json follows `apps list`: {"ok", "exitCode", "data": {"builds", "signed", "unrecognised"}} or {"ok", "exitCode", "error": {"code", "message"}}.
// Each build keeps the reasons for unusable files in "problems".
// Exit codes: 0 ok, 2 usage, 3 the listing is unavailable, 4 output not written. `--help` or `-h` prints the usage and returns 0.
// Creates a QCoreApplication, which networking needs, unless one exists.
int nightliesMain(const QStringList &args, QTextStream &out, QTextStream &err);
// The same against another bucket, for tests only.
int nightliesMainAt(const QUrl &baseUrl, const QStringList &args, QTextStream &out, QTextStream &err);
