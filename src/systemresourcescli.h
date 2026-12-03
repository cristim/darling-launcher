// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>
#include <QTextStream>

// `darling-launcher system-resources-import --volume DIR --prefix DIR [--only NAME[,NAME...]] [--dry-run] [--yes]
// [--path /ABS/MACOS/PATH]... [--link /ABS/PATH=TARGET]... [--list-file FILE] [--list]`: the headless form of the
// "Import system resources" button. The imported set is the built-in table (systemresources.h), the paths in the list
// file (default SystemResources::listFilePath()) and every --path; `--only` takes names: the table names such as
// SystemAppearance, or the full path for a listed or --path entry. Each --link creates a symlink in the prefix next to
// the first --path (a relative target that stays inside the folder holding the link) and needs a --path.
// `--list` prints the set (one line per entry: name, path, required, links) and imports nothing; it needs no volume.
// Same behavior and exit codes as frameworks-import otherwise (see frameworkscli.h).
int systemResourcesImportMain(const QStringList &args, QTextStream &out, QTextStream &err);
