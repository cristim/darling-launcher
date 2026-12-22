// SPDX-License-Identifier: GPL-3.0-or-later
#include "cli.h"
#include "core.h"
#include "depscli.h"
#include "dyldcachecli.h"
#include "frameworkscli.h"
#include "langidcli.h"
#include "libscli.h"
#include "nightliescli.h"
#include "prefixcli.h"
#include "systemresourcescli.h"
#include <QCommandLineParser>
#include <QJsonArray>
#include <QJsonDocument>
#include <cstdio>
#include <utility>

namespace LauncherCli {
TextCommand textCommand(const QString &name) {
    static const std::pair<const char *, TextCommand> commands[] = {
        {"libs", libsMain}, {"langid-import", langidImportMain}, {"frameworks-import", frameworksImportMain},
        {"system-resources-import", systemResourcesImportMain}, {"dyld-cache", dyldCacheMain}, {"nightly", nightliesMain},
        {"deps", depsMain}, {"prefix", prefixMain}};
    for (const auto &command : commands)
        if (name == command.first) return command.second;
    return nullptr;
}
// Only our own commands and help stay in the CLI. Everything else is for QApplication and the GUI's parser.
static bool cliInput(const QStringList &arguments) {
    if (arguments.contains("--help") || arguments.contains("-h") || arguments.contains("--help-all")) return true;
    if (arguments.isEmpty()) return false;
    const QString &first = arguments.first();
    return first == "apps" || first == "help" || textCommand(first);
}
static QString qtOperand(const QStringList &arguments, const QString &option) {
    QString value;
    for (qsizetype i = 0; i + 1 < arguments.size(); ++i)
        if (arguments[i] == '-' + option || arguments[i] == "--" + option) value = arguments[++i];
    return value;
}
Entry selectEntry(QStringList arguments, const QProcessEnvironment &environment, const std::function<QString(QStringList *, const QString &)> &probe) {
    Entry entry;
    const QString forced = environment.value("DARLING_LAUNCHER_HEADLESS");
    if (environment.contains("DARLING_LAUNCHER_HEADLESS") && forced != "0" && forced != "1") { entry.kind = EntryKind::Error; entry.error = "DARLING_LAUNCHER_HEADLESS must be 0 or 1 when set."; return entry; }
    bool headless = forced == "1";
    while (!arguments.isEmpty() && arguments.first() == "--headless") {
        arguments.removeFirst();
        headless = true;
    }
    entry.arguments = arguments;
    if (headless || cliInput(arguments)) return entry;
    const QString platformOption = qtOperand(arguments, "platform");
    const QString requested = platformOption.isEmpty() ? environment.value("QT_QPA_PLATFORM") : platformOption;
    for (const auto &platform : requested.split(';', Qt::SkipEmptyParts)) {
        const QString name = platform.section(':', 0, 0);
        // offscreen, vnc and the like need no desktop: leave the user's choice to Qt.
        if (name != "xcb" && name != "wayland") { entry.kind = EntryKind::Gui; return entry; }
    }
    entry.backend = probe(&entry.reasons, qtOperand(arguments, "display"));
    if (!entry.backend.isEmpty()) entry.kind = EntryKind::Gui;
    return entry;
}
bool parseMountAll(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.setApplicationDescription("Host launcher for isolated Darling prefixes");
    const QCommandLineOption mountAll("mount-all", "Mount all detected macOS volumes read-only, with desktop authentication");
    parser.addOption(mountAll);
    parser.process(arguments);
    return parser.isSet(mountAll);
}
void prepareGuiEnvironment(const Entry &entry) {
    if (entry.kind != EntryKind::Gui || entry.backend.isEmpty()) return;
    for (const auto &platform : entry.backend.split(';'))
        if (platform.section(':', 0, 0) == "wayland") { qunsetenv("WAYLAND_SOCKET"); break; }
    qputenv("QT_QPA_PLATFORM", entry.backend.toUtf8());
}
QString helpText() {
    return "Usage: darling-launcher [--headless] [help | --help]\n"
           "       darling-launcher [--headless] apps list --volume PATH\n"
           "       darling-launcher [--headless] nightly list [--json] [--limit N]\n"
           "       darling-launcher [--headless] nightly install <id> [--json]\n"
           "       darling-launcher [--headless] nightly install --macho FILE --host FILE --sums FILE [--json]\n"
           "       darling-launcher [--headless] nightly use <id> [--prefix DIR] [--json]\n"
           "       darling-launcher [--headless] nightly installed [--json]\n"
           "       darling-launcher [--headless] nightly remove <id> --yes [--json]\n"
           "       darling-launcher [--headless] libs <verb> ...       (see: libs --help)\n"
           "       darling-launcher [--headless] langid-import ...     (see: langid-import --help)\n"
           "       darling-launcher [--headless] frameworks-import ...       (see: frameworks-import --help)\n"
           "       darling-launcher [--headless] system-resources-import ... (see: system-resources-import --help)\n"
           "       darling-launcher [--headless] dyld-cache <verb> ... (see: dyld-cache --help)\n"
           "       darling-launcher [--headless] deps <check|import> ... (see: deps --help)\n"
           "       darling-launcher [--headless] prefix plan <prefix> --to ID [--from ID] [--json]\n"
           "       darling-launcher [--mount-all]  (requires a reachable desktop)\n\n"
           "help          Show this help without loading a Qt display plugin or writing settings.\n"
           "apps list     List discovered .app bundles from the explicitly named source directory.\n"
           "nightly list  List darlinghq's public binary nightlies (unsigned); installs nothing.\n"
           "nightly install    Download and install a nightly, or install downloaded files; unsigned.\n"
           "nightly use        Initialize a prefix with an installed nightly and select both.\n"
           "nightly installed  List installed nightlies and what keeps each from being removed.\n"
           "nightly remove     Delete one installed nightly that nothing uses; prefixes are kept.\n"
           "libs          Manage per-prefix imported macOS libraries (libs --help).\n"
           "langid-import Copy /usr/share/langid from a mounted volume into a prefix (langid-import --help).\n"
           "frameworks-import       Import macOS framework resources into a prefix (frameworks-import --help).\n"
           "system-resources-import Import macOS system resources into a prefix (system-resources-import --help).\n"
           "dyld-cache    Manage the private dyld shared cache store (dyld-cache --help).\n"
           "prefix plan   Say what moving a prefix to another nightly would move away, keep or be blocked by; changes nothing.\n"
           "deps          Report what an app's output says it lacks (check) and copy what you agree to (import) (deps --help).\n"
           "--headless or DARLING_LAUNCHER_HEADLESS=1 forces CLI mode on a desktop.\n"
           "The environment variable accepts 0 or 1; 0 keeps automatic display detection.\n"
           "--mount-all is GUI-only; headless invocation never mounts implicitly.\n";
}
static QJsonObject failure(const QString &message) {
    return {{"ok", false}, {"exitCode", 2}, {"error", QJsonObject{{"code", "invalid-input"}, {"message", message}}}};
}
static QJsonObject operationFailure(const QString &message) {
    return {{"ok", false}, {"exitCode", 3}, {"error", QJsonObject{{"code", "source-unavailable"}, {"message", message}}}};
}
static bool helpRequest(const QStringList &arguments) {
    if (arguments.isEmpty() || arguments == QStringList{"help"}) return true;
    if (arguments.first() == "apps") return false;
    return arguments.contains("--help") || arguments.contains("-h") || arguments.contains("--help-all");
}
QJsonObject dispatch(const QStringList &arguments) {
    if (helpRequest(arguments)) return {{"ok", true}, {"exitCode", 0}, {"data", QJsonObject{{"help", helpText()}}}};
    if (arguments.size() >= 2 && arguments[0] == "apps" && arguments[1] == "list") {
        if (arguments.size() != 4 || arguments[2] != "--volume" || arguments[3].isEmpty())
            return failure("Usage: darling-launcher apps list --volume PATH");
        QStringList bundles; QString error;
        const auto status = LauncherCore::listAppsChecked(arguments[3], &bundles, &error);
        if (status == LauncherCore::AppDiscoveryStatus::InvalidInput) return failure(error);
        if (status == LauncherCore::AppDiscoveryStatus::Unavailable) return operationFailure(error);
        QJsonArray apps;
        for (const auto &bundle : bundles) apps.append(bundle);
        return {{"ok", true}, {"exitCode", 0}, {"data", QJsonObject{{"apps", apps}}}};
    }
    return failure(arguments.contains("--mount-all") ? "Headless mode does not mount implicitly. An explicit mount command is required." : "Unknown command or option.");
}
int run(const QStringList &arguments, const QString &error) {
    const auto result = error.isEmpty() ? dispatch(arguments) : failure(error);
    const bool textHelp = error.isEmpty() && helpRequest(arguments);
    const QByteArray output = textHelp ? helpText().toUtf8() : QJsonDocument(result).toJson(QJsonDocument::Compact) + '\n';
    const int status = result.value("exitCode").toInt();
    // Signals keep their default disposition, so a stalled scan or a full pipe can be interrupted.
    if (std::fwrite(output.constData(), 1, output.size(), stdout) == size_t(output.size()) && std::fflush(stdout) == 0) return status;
    return status ? status : 4;
}
}
