// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentrun.h"
#include "discovery.h"
#include "dyldcachestore.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>
#include <unistd.h>

namespace {
// What each agent gets: a throwaway HOME-relative config directory holding only these files (of the credential
// only the named entries, empty meaning a single-provider file that is copied whole), and HTTPS to only these
// hosts (its documented model API and sign-in endpoints). refresh is left out of the copy; expiry (a path and
// "ms" or "jwt") says until when the rest works.
struct Adapter { const char *agent; QString directory, credential; QStringList extra, keys; QString refresh; QStringList expiry, hosts; };
const QList<Adapter> &adapters() {
    static const QList<Adapter> table{
        {"claude", ".claude", ".credentials.json", {}, {"claudeAiOauth", "organizationUuid"}, "claudeAiOauth.refreshToken",
         {"claudeAiOauth.expiresAt", "ms"}, {"api.anthropic.com", "platform.claude.com", "claude.ai"}},
        {"codex", ".codex", "auth.json", {}, {"auth_mode", "tokens", "last_refresh"}, "tokens.refresh_token",
         {"tokens.access_token", "jwt"}, {"api.openai.com", "auth.openai.com", "chatgpt.com"}},
        {"agy", ".gemini/antigravity-cli", "antigravity-oauth-token", {"installation_id"}, {}, {}, {},
         {"cloudcode-pa.googleapis.com", "daily-cloudcode-pa.googleapis.com", "aicode.googleapis.com", "businessaicode.googleapis.com",
          "oauth2.googleapis.com", "www.googleapis.com"}},
    };
    return table;
}

QStringList agentOptions(const QString &agent, const QString &promptFile, const QStringList &directories, const QStringList &tools) {
    if (agent == "claude") {
        // Never without a directory, so the tool list and "--" are kept; the prompt then moves to stdin.
        QStringList args = LauncherTroubleshooting::backgroundArguments(agent, {}, {directories, tools});
        args.resize(args.size() - 2);
        return args;
    }
    if (agent == "codex") {
        // Its own sandbox would make .git read-only; bubblewrap, already verified, is the boundary.
        QStringList args = LauncherTroubleshooting::backgroundArguments(agent, "-");
        const int sandbox = args.indexOf("--sandbox");
        args.replace(sandbox, "--dangerously-bypass-approvals-and-sandbox");
        args.removeAt(sandbox + 1);
        args.insert(1, "--ignore-user-config");
        return args;
    }
    QStringList args{"--no-server", "--dangerously-skip-permissions"};
    for (const QString &dir : directories) args << "--add-dir" << dir;
    return args << "--print=Follow the instructions in " + promptFile + " exactly.";
}

QString canonical(const QString &path) {
    const QString real = QFileInfo(path).canonicalFilePath();
    return real.isEmpty() ? QDir::cleanPath(path) : real;
}

bool within(const QString &path, const QString &parent) {
    return path == parent || path.startsWith(parent.endsWith('/') ? parent : parent + '/');
}

bool overlaps(const QString &a, const QString &b) { return within(a, b) || within(b, a); }

QString resolveDirectory(const QString &path, QString *error) {
    const QFileInfo info(path);
    const QString real = info.canonicalFilePath();
    if (!info.isAbsolute() || real.isEmpty() || !QFileInfo(real).isDir()) *error = "Not an existing absolute directory: " + path;
    return real;
}

// mise shims and wrappers cannot work with HOME hidden, so ask mise for the real binary.
QString agentExecutable(const QString &agent) {
    const QString found = QStandardPaths::findExecutable(agent), mise = QStandardPaths::findExecutable("mise");
    if (found.isEmpty()) return {};
    if (!mise.isEmpty() && (QFileInfo(canonical(found)).fileName() == "mise" || within(found, QDir::homePath() + "/.local/bin"))) {
        QProcess which;
        which.start(mise, {"which", agent});
        if (which.waitForFinished(5000) && which.exitStatus() == QProcess::NormalExit && which.exitCode() == 0)
            return canonical(QString::fromUtf8(which.readAllStandardOutput()).trimmed());
    }
    return canonical(found);
}

QString sandboxError(const QString &bwrap, const QProcessEnvironment &environment) {
    if (bwrap.isEmpty()) return "bubblewrap (bwrap) is not installed, so the agent was not started. Install it to run agents in the background.";
    QProcess probe;
    probe.setProcessEnvironment(environment);
    probe.start(bwrap, {"--unshare-all", "--die-with-parent", "--ro-bind", "/", "/", "/usr/bin/true"});
    if (probe.waitForFinished(5000) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) return {};
    return "bubblewrap cannot create a sandbox (are user namespaces disabled?), so the agent was not started: " + QString::fromLocal8Bit(probe.readAllStandardError()).trimmed();
}

// The command prefix that puts a run in its own systemd scope with a memory limit, and the environment it
// needs; empty when no limit can be set.
QStringList memoryScope(QProcessEnvironment *environment, qint64 bytes) {
    const QString systemd = QStandardPaths::findExecutable("systemd-run");
    if (systemd.isEmpty()) return {};
    QProcessEnvironment reaching = *environment;
    for (const char *name : {"XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS"}) // how systemd-run reaches the user manager
        if (qEnvironmentVariableIsSet(name)) reaching.insert(name, qEnvironmentVariable(name));
    const QStringList scope{systemd, "--user", "--scope", "--quiet", "-p", "MemoryMax=" + QString::number(bytes), "-p", "MemorySwapMax=0",
                            "-p", "OOMPolicy=stop", "--"};
    QProcess probe;
    probe.setProcessEnvironment(reaching);
    // A user manager without the memory controller accepts the property and ignores it.
    probe.start(systemd, scope.mid(1) + QStringList{"/usr/bin/sh", "-c",
        "read -r limit < /sys/fs/cgroup\"$(sed -n s/^0:://p /proc/self/cgroup)\"/memory.max && [ \"$limit\" != max ]"});
    if (!probe.waitForFinished(5000) || probe.exitStatus() != QProcess::NormalExit || probe.exitCode() != 0) return {};
    *environment = reaching;
    return scope;
}
}

QString AgentRun::unavailable() {
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin");
    if (!QFileInfo("/usr/bin/python3").isExecutable()) return "/usr/bin/python3 is needed to run agents in the background.";
    return sandboxError(QStandardPaths::findExecutable("bwrap"), environment);
}

QString AgentRun::refusal(const QString &agent) {
    return agent == "opencode" ? "opencode cannot run sandboxed yet: its database holds every provider's credentials and its permissions. Choose another agent." : QString();
}

QString AgentRun::precheck(const QString &agent, const Limits &limits) {
    if (const QString why = refusal(agent); !why.isEmpty()) return why;
    for (const Adapter &adapter : adapters()) {
        if (agent != adapter.agent) continue;
        const QString credential = QDir::homePath() + '/' + adapter.directory + '/' + adapter.credential;
        if (agentExecutable(agent).isEmpty()) return agent + " is not installed.";
        if (!QFileInfo(credential).isFile()) return "No " + agent + " credential at " + credential + ". Sign in with " + agent + " first.";
        QFile script(":/launcher/tools/agent-proxy.py");
        if (!script.open(QIODevice::ReadOnly)) return "The agent proxy is missing from this build.";
        // The proxy's own rule for the login, so the two cannot disagree.
        const QJsonObject spec{{"credential", credential}, {"timeout", limits.seconds}, {"keys", QJsonArray::fromStringList(adapter.keys)},
                               {"refresh", adapter.refresh}, {"expiry", QJsonArray::fromStringList(adapter.expiry)}};
        QProcess check;
        check.start("/usr/bin/python3", {"-I", "-c", QString::fromUtf8(script.readAll()), "check", QString::fromUtf8(QJsonDocument(spec).toJson(QJsonDocument::Compact))});
        if (check.waitForFinished(10000) && check.exitStatus() == QProcess::NormalExit && check.exitCode() == 0) return {};
        return "Cannot use the " + agent + " login: " + QString::fromUtf8(check.readAllStandardError()).trimmed().section('\n', -1);
    }
    return "Unsupported agent: " + agent;
}

bool AgentRun::memoryLimitAvailable() {
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin");
    return !memoryScope(&environment, Limits{}.memoryBytes).isEmpty();
}

AgentRun::Command AgentRun::sandboxed(const QString &agent, const QString &prompt, const QString &workspace,
                                      const LauncherTroubleshooting::AgentAccess &access, const QString &userCheckout,
                                      const Limits &limits) {
    Command command;
    const auto fail = [&command](const QString &error) { command.error = error; return command; };
    if (const QString why = refusal(agent); !why.isEmpty()) return fail(why);
    const Adapter *adapter = nullptr;
    for (const Adapter &candidate : adapters()) if (agent == candidate.agent) adapter = &candidate;
    if (!adapter) return fail("Unsupported agent: " + agent);
    if (limits.seconds < 1 || limits.seconds > kMaxRunSeconds) return fail("The run limit must be between 1 second and " + QString::number(kMaxRunSeconds / 3600) + " hours.");
    // An unusable size would make systemd-run or bubblewrap fail, and a run must not start unlimited because of one.
    if (limits.memoryBytes < kMinMemoryBytes || std::min({limits.tmpBytes, limits.homeBytes, limits.shmBytes}) < kMinTmpfsBytes)
        return fail("Invalid size limit: memory needs at least 16 MB, and /tmp, HOME and /dev/shm at least 1 MB each.");

    const QString home = QDir::homePath(), data = canonical(LauncherDiscovery::dataRoot());
    const QString work = resolveDirectory(workspace, &command.error);
    if (!command.valid()) return command;
    const QString workspaces = canonical(data + "/source-fixes");
    if (work == workspaces || !within(work, workspaces)) return fail("The agent workspace must be under " + workspaces + ": " + work);
    QString checkout;
    if (!userCheckout.isEmpty()) {
        checkout = resolveDirectory(userCheckout, &command.error);
        if (!command.valid()) return command;
        // Checkouts the launcher made are under its data directory; one the user names must not be HOME, above it or hidden in it.
        const QString below = '/' + QDir(canonical(home)).relativeFilePath(checkout);
        const bool hidden = within(checkout, canonical(home)) && !within(checkout, data) && below.contains("/.");
        if (within(canonical(home), checkout) || hidden || !QFileInfo::exists(checkout + "/.git")) return fail("Not a source checkout: " + checkout);
    }
    QStringList readOnly;
    for (const QString &dir : access.directories) {
        const QString real = resolveDirectory(dir, &command.error);
        if (!command.valid()) return command;
        bool allowed = (real != data && within(real, data)) || (!checkout.isEmpty() && within(real, checkout));
        for (const QString &hidden : {work, data + "/agent-run", data + "/dyld-cache", canonical(DyldCacheStore::configuredRoot())})
            allowed = allowed && !overlaps(real, hidden);
        if (!allowed) return fail("Refusing to show this directory to the agent: " + real);
        readOnly << real;
    }

    const QString executable = agentExecutable(agent), credential = home + '/' + adapter->directory + '/' + adapter->credential;
    if (executable.isEmpty()) return fail(agent + " is not installed.");
    if (!QFileInfo(credential).isFile()) return fail("No " + agent + " credential at " + credential + ". Sign in with " + agent + " first.");
    const QString python = "/usr/bin/python3";
    if (!QFileInfo(python).isExecutable()) return fail(python + " is needed to run agents in the background.");
    QFile script(":/launcher/tools/agent-proxy.py");
    if (!script.open(QIODevice::ReadOnly)) return fail("The agent proxy is missing from this build.");
    const QString proxy = QString::fromUtf8(script.readAll());

    command.environment.insert("PATH", "/usr/bin");
    for (const char *name : {"USER", "LOGNAME", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "TZ"})
        if (qEnvironmentVariableIsSet(name)) command.environment.insert(name, qEnvironmentVariable(name));
    const QString bwrap = QStandardPaths::findExecutable("bwrap");
    const QString problem = sandboxError(bwrap, command.environment);
    if (!problem.isEmpty()) return fail(problem);

    // The credential copy lives on tmpfs when there is one, so that a reboot clears it.
    const QFileInfo runtime(qEnvironmentVariable("XDG_RUNTIME_DIR"));
    const QString runs = runtime.isAbsolute() && runtime.isDir() && runtime.ownerId() == ::getuid() ? runtime.filePath() + "/darling-launcher" : data;
    const QString run = runs + "/agent-run/run-" + QUuid::createUuid().toString(QUuid::Id128).left(12);
    const QString config = home + '/' + adapter->directory, promptFile = agent == "agy" ? "launcher-prompt.md" : "";
    QStringList args{"--unshare-all", "--die-with-parent", "--new-session", "--clearenv", "--ro-bind", "/usr", "/usr"};
    for (const QString &path : {QString("/bin"), QString("/sbin"), QString("/lib"), QString("/lib64")}) {
        const QFileInfo info(path);
        if (info.isSymLink()) args << "--symlink" << info.symLinkTarget() << path;
        else if (info.exists()) args << "--ro-bind" << path << path;
    }
    args << "--ro-bind" << "/etc" << "/etc" << "--proc" << "/proc" << "--dev" << "/dev"
         << "--size" << QString::number(limits.shmBytes) << "--tmpfs" << "/dev/shm"
         << "--size" << QString::number(limits.tmpBytes) << "--tmpfs" << "/tmp" << "--size" << QString::number(limits.homeBytes) << "--tmpfs" << home
         << "--ro-bind" << run + "/private" << "/run/agent-files" << "--ro-bind" << run + "/net" << "/run/agent";
    if (!within(executable, "/usr")) {
        QString install = QFileInfo(executable).absolutePath();
        if (QFileInfo(install).fileName() == "bin") install = QFileInfo(install).absolutePath();
        if (within(canonical(home), install) || install == canonical(home + "/.local")) install = executable;
        args << "--ro-bind" << install << install;
    }
    for (const QString &dir : readOnly) args << "--ro-bind" << dir << dir;
    // The tmpfs that bubblewrap makes for / and /dev are unsized, so nothing may be written to them.
    args << "--bind" << work << work << "--remount-ro" << "/dev" << "--remount-ro" << "/" << "--chdir" << work;
    QProcessEnvironment inside = command.environment;
    inside.insert("HOME", home);
    inside.insert("PATH", QFileInfo(executable).absolutePath() + ":/usr/local/bin:/usr/bin");
    inside.insert("CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC", "1");
    for (const QString &name : inside.keys()) args << "--setenv" << name << inside.value(name);
    args << "--" << python << "-I" << "-c" << proxy << "inside" << "/run/agent/s" << "/run/agent-files" << config << "--" << executable
         << agentOptions(agent, config + '/' + promptFile, QStringList{work} + readOnly, access.tools);

    // Decided here, so that the proxy knows whether an out-of-memory count is this run's limit.
    const QStringList scope = memoryScope(&command.environment, limits.memoryBytes);
    if (scope.isEmpty()) command.warning = "This run has no memory limit: systemd-run cannot set one for your session.";
    QJsonArray extra;
    for (const QString &name : adapter->extra) extra << config + '/' + name;
    const QJsonObject spec{{"run", run}, {"parent", QCoreApplication::applicationPid()}, {"timeout", limits.seconds}, {"memory", scope.isEmpty() ? 0 : limits.memoryBytes}, {"credential", credential}, {"extra", extra}, {"promptFile", promptFile},
                           {"keys", QJsonArray::fromStringList(adapter->keys)}, {"refresh", adapter->refresh}, {"expiry", QJsonArray::fromStringList(adapter->expiry)},
                           {"hosts", QJsonArray::fromStringList(adapter->hosts)}, {"environment", QJsonObject{{"PATH", "/usr/bin"}}}};
    command.program = python;
    command.arguments = QStringList{"-I", "-c", proxy, "host", QString::fromUtf8(QJsonDocument(spec).toJson(QJsonDocument::Compact)), "--", bwrap} + args;
    command.input = prompt.toUtf8();
    if (!scope.isEmpty()) {
        command.arguments = scope.mid(1) + QStringList{command.program} + command.arguments;
        command.program = scope.first();
    }
    return command;
}
