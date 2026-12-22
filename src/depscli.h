// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>
#include <QTextStream>
#include <functional>

// `darling-launcher deps check --prefix P --app BUNDLE --log FILE`: what the app's output says it lacks and where that
// is on the macOS volume; writes nothing. `deps import` brings what the user agreed to into the prefix (appneedsapply.h).
// args are the arguments after "deps".
// Exit codes: 0 satisfied, 3 outstanding, 1 failed, 2 usage.
int depsMain(const QStringList &args, QTextStream &out, QTextStream &err);
// depsMain with the mounted macOS volumes given by the caller: the test seam.
int depsRun(const QStringList &args, QTextStream &out, QTextStream &err, const std::function<QStringList()> &mountedVolumes);
