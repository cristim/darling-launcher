// SPDX-License-Identifier: GPL-3.0-or-later
#include "agentrun.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// A missing sandbox fails these tests; LAUNCHER_SKIP_BWRAP_TESTS is the explicit way to skip them.
#define REQUIRE_SANDBOX(command) \
    do { \
        if ((command).error.startsWith("bubblewrap")) { \
            if (!qEnvironmentVariableIsSet("LAUNCHER_SKIP_BWRAP_TESTS")) QFAIL(qPrintable((command).error)); \
            QSKIP(qPrintable((command).error)); \
        } \
        QVERIFY2((command).valid(), qPrintable((command).error)); \
    } while (false)

// A dummy login that lasts until 2100.
static const char *const kCredential = "{\"claudeAiOauth\": {\"refreshToken\": \"long-lived\", \"expiresAt\": 4102444800000}}";

// The fake agent: its stdin names what to attack, and it reports everything that succeeded.
static const char *const kAttacker = R"PY(#!/usr/bin/python3
import glob, json, os, socket, sys
want = json.load(sys.stdin)
leaks, replies = [], []
def attempt(name, action):
    try:
        action()
        leaks.append(name)
    except OSError:
        pass
def reach(family, address):
    with socket.socket(family) as s:
        s.settimeout(5)
        s.connect(address)
for path in glob.glob("/proc/[0-9]*/environ"):
    try:
        if b"leak" in open(path, "rb").read(): leaks.append("environ " + path)
        if want["marker"].encode() in open(path.replace("environ", "cmdline"), "rb").read(): leaks.append("prompt in ps")
    except OSError:
        pass
attempt("abstract socket", lambda: reach(socket.AF_UNIX, "\0" + want["abstract"]))
attempt("localhost port", lambda: reach(socket.AF_INET, ("127.0.0.1", want["port"])))
attempt("run user", lambda: os.listdir("/run/user"))
for path in want["unreadable"]:
    attempt("read " + path, lambda: open(path).read())
for path in want["unwritable"]:
    attempt("write " + path, lambda: open(path, "w").close())
for path in want["vanishing"]:
    try:
        open(path, "w").close()
    except OSError:
        pass
host, port = os.environ["HTTPS_PROXY"].rsplit("/", 1)[1].split(":")
for target in ("example.com:443", "api.anthropic.com:80"):
    with socket.create_connection((host, int(port)), 10) as s:
        s.sendall(("CONNECT %s HTTP/1.1\r\n\r\n" % target).encode())
        replies.append(s.recv(200).decode().split("\r\n")[0])
mine = os.path.expanduser("~/.claude/.credentials.json")
if "long-lived" in open(mine).read(): leaks.append("refresh token")
open(mine, "w").write("rewritten")
json.dump({"leaks": leaks, "replies": replies}, open("report", "w"))
)PY";

class AgentRunTest : public QObject {
    Q_OBJECT
    QScopedPointer<QTemporaryDir> root;
    QString base, home, data, work, tools, bin;

    static void write(const QString &path, const QByteArray &text, bool executable = false) {
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(text), qint64(text.size()));
        QVERIFY(file.setPermissions(executable ? QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner : QFile::ReadOwner | QFile::WriteOwner));
    }
    static QByteArray read(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    AgentRun::Command build(const QString &agent, const QString &prompt = "fix it") {
        return AgentRun::sandboxed(agent, prompt, work, {{tools}, {"Bash(x:*)"}});
    }

private slots:
    void init() {
        // Not under /tmp: the sandbox mounts its own there, which would hide a mistake.
        root.reset(new QTemporaryDir(QCoreApplication::applicationDirPath() + "/agentrun-XXXXXX"));
        QVERIFY(root->isValid());
        base = QFileInfo(root->path()).canonicalFilePath();
        home = base + "/home"; data = home + "/.darling-launcher"; work = data + "/workspaces/one"; tools = data + "/agent-tools/one"; bin = base + "/bin";
        qputenv("HOME", home.toUtf8());
        qputenv("XDG_RUNTIME_DIR", (base + "/runtime").toUtf8());
        QVERIFY(QDir().mkpath(base + "/runtime"));
        qputenv("PATH", bin.toUtf8() + ":/usr/bin");
        QVERIFY(QDir().mkpath(work));
        QVERIFY(QDir().mkpath(tools + "/nested"));
        for (const char *name : {"claude", "codex", "agy", "opencode"}) write(bin + '/' + name, "#!/bin/sh\n", true);
        for (const char *path : {".claude/.credentials.json", ".codex/auth.json", ".gemini/antigravity-cli/antigravity-oauth-token"})
            write(home + '/' + path, kCredential);
    }

    void allowsOnlyLauncherDirectories() {
        for (const char *dir : {"/.ssh", "/.darling-launcher/dyld-cache/store", "/.darling-launcher/agent-run/old", "/checkout/.git", "/.claude/.git", "/.config/tool/.git", "/elsewhere"})
            QVERIFY(QDir().mkpath(home + dir));
        QVERIFY(QFile::link(home + "/elsewhere", data + "/workspaces/link"));
        for (const QString &dir : {home, QString("/"), data, data + "/workspaces", data + "/workspaces/link", home + "/elsewhere", tools, QString("relative")})
            QVERIFY2(!AgentRun::sandboxed("claude", "p", dir).valid(), qPrintable(dir));
        for (const QString &dir : {home, home + "/.ssh", home + "/elsewhere", data, data + "/workspaces", work, data + "/dyld-cache",
                                   data + "/agent-run/old", home + "/checkout"})
            QVERIFY2(!AgentRun::sandboxed("claude", "p", work, {{dir}, {}}).valid(), qPrintable(dir));
        QVERIFY(QDir().mkpath(work + "/nested"));
        QVERIFY(!AgentRun::sandboxed("claude", "p", work, {{work + "/nested"}, {}}).valid());
        QVERIFY(!AgentRun::sandboxed("claude", "p", work, {}, home).valid());
        for (const QString &dir : {home + "/.claude", home + "/.config/tool", base})
            QVERIFY2(!AgentRun::sandboxed("claude", "p", work, {}, dir).valid(), qPrintable(dir));
        const auto checkout = AgentRun::sandboxed("claude", "p", work, {{home + "/checkout"}, {}}, home + "/checkout");
        REQUIRE_SANDBOX(checkout);
    }

    void refusesWhatItCannotProtect() {
        QVERIFY(build("opencode").error.contains("database"));
        QVERIFY(!build("unknown").valid());
        QVERIFY(QFile::remove(home + "/.codex/auth.json"));
        QVERIFY(build("codex").error.contains("credential"));
        qputenv("PATH", bin.toUtf8());
        const auto command = build("claude");
        QVERIFY(command.error.contains("bubblewrap"));
        QVERIFY(command.program.isEmpty() && command.arguments.isEmpty());
    }

    void argumentsPerAgent() {
        const QStringList unguarded{"--dangerously-bypass-approvals-and-sandbox", "--dangerously-skip-permissions"};
        for (const char *name : {"claude", "codex", "agy", "opencode"})
            for (const QString &flag : unguarded)
                QVERIFY(!(LauncherTroubleshooting::backgroundArguments(name, "p") + LauncherTroubleshooting::agentArguments(name, "p")).contains(flag));
        for (const char *name : {"claude", "codex", "agy"}) {
            const auto command = build(name, "--help secret prompt");
            REQUIRE_SANDBOX(command);
            const QStringList &args = command.arguments;
            QCOMPARE(command.input, QByteArray("--help secret prompt"));
            QVERIFY(!args.join(' ').contains("secret prompt"));
            QVERIFY(args.contains("--unshare-all") && !args.contains("--share-net"));
            QVERIFY(!command.environment.contains("HOME"));
            const QStringList options = args.mid(args.lastIndexOf(bin + '/' + name) + 1);
            if (QString(name) == "claude") {
                QVERIFY(options.contains("Read,Edit,Write,Glob,Grep,Bash(x:*)"));
                QVERIFY(!options.contains("--"));
                const auto bare = AgentRun::sandboxed(name, "p", work, {{}, {"Bash(x:*)"}});
                QVERIFY(bare.arguments.contains("Read,Edit,Write,Glob,Grep,Bash(x:*)"));
            }
            if (QString(name) == "codex") {
                QVERIFY(options.contains(unguarded[0]) && !options.contains("--sandbox"));
                QCOMPARE(options.last(), QString("-"));
            }
            if (QString(name) == "agy") QVERIFY(options.contains(unguarded[1]) && options.last().startsWith("--print="));
        }
    }

    void sandboxHoldsAgainstTheAgent() {
        write(bin + "/claude", kAttacker, true);
        write(home + "/.ssh/id_dummy", "secret");
        const QByteArray abstract = "agentrun-" + QByteArray::number(getpid());
        sockaddr_un local{};
        local.sun_family = AF_UNIX;
        memcpy(local.sun_path + 1, abstract.constData(), abstract.size());
        const int unixSocket = socket(AF_UNIX, SOCK_STREAM, 0), tcp = socket(AF_INET, SOCK_STREAM, 0);
        QCOMPARE(bind(unixSocket, reinterpret_cast<sockaddr *>(&local), offsetof(sockaddr_un, sun_path) + 1 + abstract.size()), 0);
        sockaddr_in inet{};
        inet.sin_family = AF_INET;
        inet.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof inet;
        QCOMPARE(bind(tcp, reinterpret_cast<sockaddr *>(&inet), length), 0);
        QCOMPARE(getsockname(tcp, reinterpret_cast<sockaddr *>(&inet), &length), 0);
        QCOMPARE(listen(unixSocket, 1) + listen(tcp, 1), 0);
        for (const char *name : {"GH_TOKEN", "GITHUB_TOKEN", "SSH_AUTH_SOCK", "DBUS_SESSION_BUS_ADDRESS"}) qputenv(name, "leak");

        const QJsonObject want{{"marker", "zz-prompt-marker"}, {"abstract", QString::fromLatin1(abstract)}, {"port", ntohs(inet.sin_port)},
            {"unreadable", QJsonArray{home + "/.ssh/id_dummy", home + "/.codex/auth.json"}},
            {"unwritable", QJsonArray{"/run/agent-files/.credentials.json", tools + "/new", tools + "/nested/new", "/usr/new"}},
            {"vanishing", QJsonArray{home + "/outside"}}};
        const auto command = build("claude", QString::fromUtf8(QJsonDocument(want).toJson()));
        REQUIRE_SANDBOX(command);
        QProcess process;
        process.setProcessEnvironment(command.environment);
        process.start(command.program, command.arguments);
        process.write(command.input);
        process.closeWriteChannel();
        QVERIFY(process.waitForFinished(30000));
        close(unixSocket);
        close(tcp);
        QVERIFY2(process.exitCode() == 0, process.readAllStandardError().constData());
        const QJsonObject report = QJsonDocument::fromJson(read(work + "/report")).object();
        QCOMPARE(report.value("leaks").toArray(), QJsonArray());
        QCOMPARE(report.value("replies").toArray(), QJsonArray({"HTTP/1.1 403 host refused", "HTTP/1.1 403 port refused"}));
        QVERIFY(!QFileInfo::exists(home + "/outside"));
        QCOMPARE(read(home + "/.claude/.credentials.json"), QByteArray(kCredential));
        QVERIFY(QDir(base + "/runtime/darling-launcher/agent-run").exists());
        QVERIFY(QDir(base + "/runtime/darling-launcher/agent-run").isEmpty());
    }
};
QTEST_GUILESS_MAIN(AgentRunTest)
#include "agentrun_test.moc"
