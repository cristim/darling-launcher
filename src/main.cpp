// SPDX-License-Identifier: GPL-3.0-or-later
#include "window.h"
#include "cli.h"
#include "displayprobe.h"
#include "dyldcachecli.h"
#include "langidcli.h"
#include "libscli.h"
#include "log.h"
#include "stagesupervisor.h"
#include <QApplication>
#include <QByteArray>
#include <QDir>
#include <QTextStream>
#include <QTimer>
#include <cstdio>
#include <cstring>
int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], StageSupervisor::Flag) == 0) return StageSupervisor::run(argc, argv);
    QStringList arguments;
    for (int i = 1; i < argc; ++i) {
        const QByteArray raw(argv[i]); const QString argument = QString::fromLocal8Bit(raw);
        if (argument.toLocal8Bit() != raw) {
            QCoreApplication app(argc, argv); app.setApplicationName("Darling Launcher");
            return LauncherCli::run(app, {}, "Command arguments must round-trip through the local text encoding without loss.");
        }
        arguments << argument;
    }
    if (arguments.size() == 1 && (arguments.first() == "--internal-display-probe=xcb" || arguments.first() == "--internal-display-probe=wayland")) {
        QCoreApplication app(argc, argv); return LauncherDisplay::probe(arguments.first().section('=', 1));
    }
    const auto entry = LauncherCli::selectEntry(arguments, QProcessEnvironment::systemEnvironment(), LauncherDisplay::availableBackend);
    for (const auto &reason : entry.reasons) fprintf(stderr, "%s\n", qPrintable(reason));
    if (entry.kind == LauncherCli::EntryKind::Cli && !entry.arguments.isEmpty()) {
        const QString &command = entry.arguments.first();
        if (command == "libs" || command == "langid-import" || command == "dyld-cache") {
            const QStringList subArgs = entry.arguments.mid(1);
            QTextStream out(stdout), err(stderr);
            if (command == "libs") return libsMain(subArgs, out, err);
            if (command == "langid-import") return langidImportMain(subArgs, out, err);
            return dyldCacheMain(subArgs, out, err);
        }
    }
    if (entry.kind != LauncherCli::EntryKind::Gui) {
        QCoreApplication app(argc, argv); app.setApplicationName("Darling Launcher");
        return LauncherCli::run(app, entry.arguments, entry.error);
    }
    LauncherCli::prepareGuiEnvironment(entry);
    QApplication app(argc, argv);
    app.setApplicationName("Darling Launcher");
    LauncherLog::installQtHandler();
    LauncherLog::write("app", "started, data folder " + QDir::homePath() + "/.darling-launcher");
    Window window({}, entry.mountAll);
    window.show();
    QTimer::singleShot(0, &window, [&window] { window.offerRuntimeSetup(); });
    return app.exec();
}
