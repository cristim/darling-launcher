// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QStringList>
#include <QTextStream>
#include <functional>

namespace LauncherCli {
enum class EntryKind { Gui, Cli, Error };
struct Entry { EntryKind kind = EntryKind::Cli; QStringList arguments, reasons; QString backend, error; };
// The subcommands that write their own text output and exit codes; nullptr for any other name.
using TextCommand = int (*)(const QStringList &args, QTextStream &out, QTextStream &err);
TextCommand textCommand(const QString &name);
// The GUI path's command line, after QApplication removed its own options. Exits on an unknown option.
bool parseMountAll(const QStringList &arguments);
Entry selectEntry(QStringList arguments, const QProcessEnvironment &environment, const std::function<QString(QStringList *, const QString &)> &probe);
void prepareGuiEnvironment(const Entry &entry);
QString helpText();
QJsonObject dispatch(const QStringList &arguments);
int run(const QStringList &arguments, const QString &error = {});
}
