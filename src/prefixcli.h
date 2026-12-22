// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QTextStream>

// `darling-launcher prefix plan <prefix> --to ID [--from ID] [--json]`; args follow `prefix`. Exit codes follow
// `nightly list`: 0 planned (also with blocking entries), 2 usage, 3 refused, 4 output not written.
int prefixMain(const QStringList &args, QTextStream &out, QTextStream &err);
