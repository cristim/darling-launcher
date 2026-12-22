// SPDX-License-Identifier: GPL-3.0-or-later
#include "window.h"
#include "cli.h"
#include "discovery.h"
#include "displayprobe.h"
#include "fixverify.h"
#include "log.h"
#include "nightlystore.h"
#include "prsubmit.h"
#include "stagesupervisor.h"
#include <QApplication>
#include <QByteArray>
#include <QDir>
#include <QMessageBox>
#include <QTextStream>
#include <QTimer>
#include <QtConcurrentRun>
#include <cstdio>
#include <cstring>
int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], StageSupervisor::Flag) == 0) return StageSupervisor::run(argc, argv);
    QStringList arguments;
    for (int i = 1; i < argc; ++i) {
        const QByteArray raw(argv[i]); const QString argument = QString::fromLocal8Bit(raw);
        if (argument.toLocal8Bit() != raw) {
            return LauncherCli::run({}, "Command arguments must round-trip through the local text encoding without loss.");
        }
        arguments << argument;
    }
    if (arguments.size() == 1 && (arguments.first() == "--internal-display-probe=xcb" || arguments.first() == "--internal-display-probe=wayland")) {
        QCoreApplication app(argc, argv); return LauncherDisplay::probe(arguments.first().section('=', 1));
    }
    const auto entry = LauncherCli::selectEntry(arguments, QProcessEnvironment::systemEnvironment(), LauncherDisplay::availableBackend);
    for (const auto &reason : entry.reasons) fprintf(stderr, "%s\n", qPrintable(reason));
    if (entry.kind == LauncherCli::EntryKind::Cli && !entry.arguments.isEmpty()) {
        if (const auto command = LauncherCli::textCommand(entry.arguments.first())) {
            QTextStream out(stdout), err(stderr);
            return command(entry.arguments.mid(1), out, err);
        }
    }
    if (entry.kind != LauncherCli::EntryKind::Gui) return LauncherCli::run(entry.arguments, entry.error);
    LauncherCli::prepareGuiEnvironment(entry);
    PrSubmission::sweep();
    QApplication app(argc, argv);
    app.setApplicationName("Darling Launcher");
    LauncherLog::installQtHandler();
    LauncherLog::write("app", "started, data folder " + QDir::homePath() + "/.darling-launcher");
    // Interrupted removals can hold tens of thousands of files, so the window does not wait for them.
    (void)QtConcurrent::run([dataRoot = LauncherDiscovery::dataRoot()] {
        const QString leftover = NightlyStore::sweep(dataRoot);
        if (!leftover.isEmpty()) LauncherLog::write("app", leftover);
    });
    const bool mountAll = LauncherCli::parseMountAll(app.arguments());
    Window window({}, mountAll);
    window.show();
    for (const auto &run : FixVerify::sweep()) {
        const QString text = "The launcher ended while a fix was being verified. An app may still be running with the built library in " + run.prefix + ". Stop Darling in this prefix before you use it.";
        LauncherLog::write("app", text);
        auto *box = new QMessageBox(QMessageBox::Warning, "Interrupted verification", text, QMessageBox::Ok, &window);
        box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose); box->show();
    }
    QTimer::singleShot(0, &window, [&window] { window.offerRuntimeSetup(); });
    return app.exec();
}
