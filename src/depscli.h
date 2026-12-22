// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>
#include <QTextStream>

// `darling-launcher deps check --prefix P --app BUNDLE --log FILE`: what the app's output says it lacks and where that
// is on the macOS volume. args are the arguments after "deps". Writes nothing to disk.
// Exit codes: 0 satisfied, 3 outstanding, 1 failed, 2 usage.
int depsMain(const QStringList &args, QTextStream &out, QTextStream &err);
