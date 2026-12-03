// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>
#include <QTextStream>

// `darling-launcher system-resources-import --volume DIR --prefix DIR [--only NAME[,NAME...]] [--dry-run] [--yes]`: the headless
// form of the "Import system resources" button, for the table in systemresources.h (`--only` takes table names such as
// SystemAppearance). Same behavior and exit codes as frameworks-import (see frameworkscli.h).
int systemResourcesImportMain(const QStringList &args, QTextStream &out, QTextStream &err);
