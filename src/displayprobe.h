// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QString>
#include <QStringList>

namespace LauncherDisplay {
int probe(const QString &backend);
// The reachable entries of QT_QPA_PLATFORM in the user's order with their options, or all reachable backends
// in default order when none is named. Qt falls through the ';' list if a plugin fails to load.
QString orderedPlatforms(const QString &requested, const QStringList &available);
QString availableBackend(QStringList *reasons, const QString &display = {});
}
