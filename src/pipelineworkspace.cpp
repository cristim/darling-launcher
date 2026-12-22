// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipelineworkspace.h"
#include "discovery.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
namespace {
constexpr qint64 MaxTrace = 64 * 1024 * 1024, MaxScanned = 8 * 1024 * 1024;
QByteArray local(const QString &s) { return s.toLocal8Bit(); }
QString sysError() { return QString::fromLocal8Bit(strerror(errno)); }
QString sha256(const QByteArray &b) { return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex()); }
// Reads a regular, non-symlink file; empty optional-like result via ok flag.
QByteArray readRegular(int dir, const QString &name, qint64 limit, QString *error) {
    const int fd = ::openat(dir, local(name).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { *error = "cannot open " + name + ": " + sysError(); return {}; }
    struct stat st {};
    QByteArray data;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) *error = name + " is not a regular file";
    else if (st.st_size > limit) *error = name + " is larger than " + QString::number(limit) + " bytes";
    else {
        data.resize(st.st_size);
        qint64 got = 0;
        while (got < data.size()) { const ssize_t n = ::read(fd, data.data() + got, size_t(data.size() - got)); if (n <= 0) break; got += n; }
        if (got != data.size()) *error = "short read of " + name;
    }
    ::close(fd);
    return error->isEmpty() ? data : QByteArray();
}
// The compliance ruling (s2) allows names, library, arch, counts, call order and raw argument registers;
// anything else (caller address, PC, backtrace, stack, dereferenced memory) refuses the whole trace.
// Per-key schema of a trace record (compliance ruling F1). Only the ruling's fields: names, library, arch,
// count, order of first calls and raw argument registers; app/version/kind/weak as short metadata.
// Anything else, including image, offset, position or time fields, refuses the whole trace.
QString vetValue(const QString &key, const QJsonValue &v, int depth) {
    static const QRegularExpression word("^0x[0-9a-f]{1,16}$"), wide("^0x[0-9a-f]{1,32}$"), intReg("^(?:x[0-8]|rdi|rsi|rdx|rcx|r8|r9)$"), fpReg("^(?:[qdv][0-7]|xmm[0-7])$");
    auto text = [&](int max) { const QString s = v.toString(); return v.isString() && !s.isEmpty() && s.size() <= max && std::none_of(s.begin(), s.end(), [](QChar c) { return c.category() == QChar::Other_Control || c.category() == QChar::Other_Format; }); };
    auto integer = [&] { return v.isDouble() && v.toDouble() >= 0 && v.toDouble() == double(qint64(v.toDouble())); };
    auto regWord = [&](const QJsonValue &x) { return (x.isDouble() && x.toDouble() == double(qint64(x.toDouble()))) || (x.isString() && word.match(x.toString()).hasMatch()); };
    if (key == "symbol" || key == "sym" || key == "name" || key == "library" || key == "lib" || key == "framework" || key == "dylib" || key == "app") return text(512) ? QString() : "a name of at most 512 characters";
    if (key == "arch" || key == "version" || key == "kind") return text(32) ? QString() : "a short string";
    if (key == "count" || key == "calls" || key == "seq" || key == "sequence" || key == "order") return integer() ? QString() : "a non-negative integer";
    if (key == "weak") return v.isBool() ? QString() : "true or false";
    if (intReg.match(key).hasMatch()) return regWord(v) ? QString() : "an integer or 0x hex word";
    if (fpReg.match(key).hasMatch()) return v.isString() && wide.match(v.toString()).hasMatch() ? QString() : "0x hex of at most 32 digits";
    if (key == "regs" || key == "args" || key == "arg_regs" || key == "fp_regs") {
        const bool fp = key == "fp_regs";
        if (v.isObject() && depth == 0) {
            const QJsonObject o = v.toObject();
            if (o.size() > 9) return "at most 9 registers";
            for (auto it = o.begin(); it != o.end(); ++it) {
                const QString inner = it.key().normalized(QString::NormalizationForm_KC).toLower();
                if (!(fp ? fpReg : intReg).match(inner).hasMatch()) return "register names only";
                if (const QString e = vetValue(inner, it.value(), depth + 1); !e.isEmpty()) return e;
            }
            return {};
        }
        if (!v.isArray() || v.toArray().size() > (fp ? 8 : 9)) return fp ? "an array of at most 8 values" : "an array of at most 9 values";
        for (const auto &x : v.toArray()) if (fp ? !(x.isString() && wide.match(x.toString()).hasMatch()) : !regWord(x)) return "raw register words only";
        return {};
    }
    return "a field the compliance ruling does not allow";
}
// QJsonObject keeps only the last of a repeated key, so vetting the parsed object would not cover the raw bytes
// that get imported. Returns the first key repeated within one object at any depth; the line must already be valid JSON.
QString duplicateKey(const QByteArray &line) {
    struct Frame { bool object; bool expectKey; QSet<QString> keys; };
    QList<Frame> stack;
    for (qsizetype i = 0; i < line.size(); ++i) {
        const char c = line.at(i);
        if (c == '{' || c == '[') { stack.append({c == '{', c == '{', {}}); continue; }
        if (c == '}' || c == ']') { if (!stack.isEmpty()) stack.removeLast(); continue; }
        if (c == ',' && !stack.isEmpty()) { stack.last().expectKey = stack.last().object; continue; }
        if (c != '"') continue;
        qsizetype end = i + 1;
        while (end < line.size() && line.at(end) != '"') end += line.at(end) == '\\' ? 2 : 1;
        if (!stack.isEmpty() && stack.last().expectKey) {
            const QJsonArray wrapped = QJsonDocument::fromJson("[" + line.mid(i, end - i + 1) + "]").array();
            const QString key = wrapped.isEmpty() ? QString() : wrapped.first().toString();
            if (stack.last().keys.contains(key)) return key;
            stack.last().keys.insert(key);
            stack.last().expectKey = false;
        }
        i = end;
    }
    return {};
}
QString vetTrace(const QByteArray &data) {
    constexpr int MaxLine = 64 * 1024;
    int n = 0;
    for (const QByteArray &line : data.split('\n')) {
        ++n;
        if (line.trimmed().isEmpty()) continue;
        if (line.size() > MaxLine) return QString("Trace line %1 is longer than %2 bytes.").arg(n).arg(MaxLine);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) return QString("Trace line %1 is not a JSON object.").arg(n);
        if (const QString dup = duplicateKey(line); !dup.isEmpty())
            return QString("Trace line %1 repeats the key \"%2\".").arg(n).arg(dup.left(40));
        const QJsonObject o = doc.object();
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QString key = it.key().normalized(QString::NormalizationForm_KC).toLower();
            if (const QString e = vetValue(key, it.value(), 0); !e.isEmpty())
                return QString("Trace line %1, field \"%2\": the compliance ruling allows only %3 here.").arg(n).arg(key.left(40), e);
        }
    }
    return {};
}
QString writeNew(int dir, const QString &name, const QByteArray &data) {
    const int fd = ::openat(dir, local(name).constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return "cannot create " + name + ": " + sysError();
    const bool ok = ::write(fd, data.constData(), size_t(data.size())) == data.size() && ::fchmod(fd, 0600) == 0 && ::fsync(fd) == 0;
    ::close(fd);
    return ok ? QString() : "cannot write " + name;
}
int openDir(const QString &path) { return ::open(local(path).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }
// For *at() calls on a run root that may be locked to 0100: O_PATH needs no read permission.
int openPath(const QString &path) { return ::open(local(path).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }
// chmod of the folder an O_PATH descriptor holds (fchmod refuses one), so a link swapped in cannot redirect it.
bool chmodFd(int fd, mode_t mode) { return ::chmod(("/proc/self/fd/" + QByteArray::number(fd)).constData(), mode) == 0; }
QString makePrivateDir(int at, const QString &name) {
    if (::mkdirat(at, local(name).constData(), 0700) != 0 && errno != EEXIST) return "cannot create " + name + ": " + sysError();
    struct stat st {};
    if (::fstatat(at, local(name).constData(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) return name + " is not a directory";
    return {};
}
// Directories locked while another stage runs: run-root children other than the active stage.
QStringList lockable(int rootFd) {
    static const QRegularExpression names("^(?:research|spec|impl|validate|recon|handoff|(?:research|spec|impl|validate|recon)\\.tainted)$");
    QStringList out;
    for (const QString &n : QDir(QString("/proc/self/fd/%1").arg(rootFd)).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks))
        if (names.match(n).hasMatch()) out << n;
    return out;
}
// Adds owner bits to our own folder or single-link file, never following a symlink; true for a folder.
bool grant(int at, const QByteArray &name, mode_t dirBits, mode_t fileBits) {
    struct stat st {};
    if (::fstatat(at, name.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0 || st.st_uid != ::geteuid()) return false;
    const mode_t bits = S_ISDIR(st.st_mode) ? dirBits : S_ISREG(st.st_mode) && st.st_nlink == 1 ? fileBits : 0;
    if ((st.st_mode & bits) != bits) ::fchmodat(at, name.constData(), (st.st_mode & 07777) | bits, AT_SYMLINK_NOFOLLOW);
    return S_ISDIR(st.st_mode);
}
// Evidence that is moved aside stays fully readable, so later stages can still be compared with it.
void openTree(int at, const QByteArray &name, int depth = 0) {
    if (!grant(at, name, S_IRWXU, S_IRUSR) || depth > 64) return;
    const int fd = ::openat(at, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    QList<QByteArray> names;
    SafeFs::listDir(fd, &names); // what stays unreadable is reported by the later checks
    for (const QByteArray &n : names) openTree(fd, n, depth + 1);
    ::close(fd);
}
// sha256 of a regular file of any size, streamed; empty if it cannot be read.
QString hashPath(const QByteArray &path) {
    const int fd = ::open(path.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st {};
    QCryptographicHash hash(QCryptographicHash::Sha256); char buf[65536]; ssize_t n = 0; bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    while (ok && (n = ::read(fd, buf, sizeof buf)) > 0) hash.addData(QByteArrayView(buf, n));
    ::close(fd);
    return ok && n == 0 ? QString::fromLatin1(hash.result().toHex()) : QString();
}
QByteArray readPath(const QByteArray &path, qint64 limit) {
    const int fd = ::open(path.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    QFile f;
    return fd >= 0 && f.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle) ? f.read(limit) : QByteArray();
}
}
QString PipelineWorkspace::close(QString *closedPath) const {
    // A finished run is renamed to a random name in the unlistable base and set to mode 000, so a path an agent
    // saw earlier (its brief, the launcher log) no longer leads to it. Same-uid agents can still chmod a path they know.
    const QString target = root + ".closed-" + QUuid::createUuid().toString(QUuid::Id128);
    // Held before the rename, so the mode change reaches the run folder and nothing a link names.
    const int fd = openPath(root);
    if (fd < 0 || ::rename(local(root).constData(), local(target).constData()) != 0) {
        const QString error = "cannot close " + root + ": " + sysError();
        if (fd >= 0) ::close(fd);
        return error;
    }
    if (closedPath) *closedPath = target;
    const QString error = chmodFd(fd, 0) ? QString() : "cannot close " + target + ": " + sysError();
    ::close(fd);
    return error;
}
QString PipelineWorkspace::defaultBase() { return LauncherDiscovery::dataRoot() + "/missing-symbol"; }
PipelineWorkspace PipelineWorkspace::create(const QString &base, QString *error) {
    PipelineWorkspace ws;
    // The base folder is never listable (0300), so a stage agent cannot find other runs' folders.
    const int baseFd = QDir().mkpath(base) ? openPath(base) : -1;
    const bool unlisted = baseFd >= 0 && chmodFd(baseFd, BaseMode);
    if (baseFd >= 0) ::close(baseFd);
    if (!unlisted) { *error = "cannot create " + base; return ws; }
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces), root = base + '/' + id;
    if (::mkdir(local(root).constData(), 0700) != 0) { *error = "cannot create " + root + ": " + sysError(); return ws; }
    const int fd = openDir(root);
    if (fd < 0) { *error = "cannot open " + root; return ws; }
    for (const QString &d : HandoffStore::Stages + QStringList{"handoff"}) if (const QString e = makePrivateDir(fd, d); !e.isEmpty() && error->isEmpty()) *error = e;
    ::close(fd);
    if (error->isEmpty()) { ws.root = root; ws.runId = id; }
    return ws;
}
QString PipelineWorkspace::importTrace(const QString &path) const {
    QString error; const QFileInfo info(path);
    const int dir = openDir(info.absolutePath());
    if (dir < 0) return "cannot open the trace folder " + info.absolutePath();
    const QByteArray data = readRegular(dir, info.fileName(), MaxTrace, &error);
    ::close(dir);
    if (!error.isEmpty()) return error;
    if (const QString problem = vetTrace(data); !problem.isEmpty())
        return problem + " The tracer may be non-compliant: the trace is not used; report it to compliance.";
    const int research = openDir(stageDir("research"));
    if (research < 0) return "cannot open the research workspace";
    QString result = makePrivateDir(research, "trace");
    const int trace = result.isEmpty() ? ::openat(research, "trace", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (result.isEmpty()) result = trace < 0 ? "cannot open research/trace" : writeNew(trace, "T0.jsonl", data);
    if (result.isEmpty()) placed.insert("research/trace/T0.jsonl", sha256(data));
    if (trace >= 0) ::close(trace);
    ::close(research);
    return result;
}
QString PipelineWorkspace::deliver(const HandoffStore::Release &release, const QString &stage) const {
    if (release.name.contains('/')) return "invalid release name";
    QString error;
    const int hand = openDir(root + "/handoff");
    if (hand < 0) return "cannot open the handoff folder";
    const QByteArray data = readRegular(hand, release.name, HandoffStore::MaxInput, &error);
    ::close(hand);
    if (!error.isEmpty()) return error;
    if (sha256(data) != release.sha256) return release.name + " no longer matches its audit record";
    const int dir = openDir(stageDir(stage));
    if (dir < 0) return "cannot open the " + stage + " workspace";
    QString result = makePrivateDir(dir, "inputs");
    const int inputs = result.isEmpty() ? ::openat(dir, "inputs", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (result.isEmpty()) result = inputs < 0 ? "cannot open " + stage + "/inputs" : writeNew(inputs, release.name, data);
    if (result.isEmpty()) placed.insert(stage + "/inputs/" + release.name, release.sha256);
    if (inputs >= 0) ::close(inputs);
    ::close(dir);
    return result;
}
void PipelineWorkspace::notePlaced(const QString &stage, const QString &rel, const QByteArray &data) const { placed.insert(stage + '/' + rel, sha256(data)); }
bool PipelineWorkspace::placedByLauncher(const QString &stage, const QString &rel) const {
    const QString key = stage + '/' + rel;
    return placed.contains(key) && placed.contains(key, hashPath(local(root + '/' + key)));
}
QString PipelineWorkspace::lockFor(const QString &stage) {
    const int rootFd = openPath(root);
    if (rootFd < 0) return "cannot open " + root;
    QString error;
    auto lock = [&](const QString &name, unsigned mode) {
        struct stat st {};
        if (beforeChmod) beforeChmod(name);
        const int fd = ::openat(rootFd, local(name).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const bool done = fd >= 0 && chmodFd(fd, mode) && ::fstat(fd, &st) == 0;
        if (!done) error = "cannot lock " + name + ": " + sysError();
        if (fd >= 0) ::close(fd);
        if (!done) return;
        locked.insert(name, {quint64(st.st_ino), qint64(st.st_ctim.tv_sec), qint64(st.st_ctim.tv_nsec), unsigned(st.st_mode & 07777)});
    };
    for (const QString &name : lockable(rootFd)) if (name != stage) lock(name, 0);
    lock(".", 0100);
    ::close(rootFd);
    struct stat st {};
    if (::stat(local(QFileInfo(root).absolutePath()).constData(), &st) != 0) return "cannot check the base folder";
    baseInode = quint64(st.st_ino);
    return error;
}
void PipelineWorkspace::openForReport(const QString &stage) const {
    grant(AT_FDCWD, local(root), S_IXUSR, 0);
    const int rootFd = openPath(root);
    if (rootFd < 0) return;
    grant(rootFd, local(stage), S_IXUSR, 0);
    if (const int stageFd = ::openat(rootFd, local(stage).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); stageFd >= 0) {
        grant(stageFd, "OUTPUT.md", 0, S_IRUSR);
        ::close(stageFd);
    }
    ::close(rootFd);
}
QString PipelineWorkspace::unlock(bool *tampered) {
    *tampered = false;
    const int rootFd = openPath(root);
    if (rootFd < 0) return "cannot open " + root;
    // Without search permission no child can be checked or restored; keep `locked` so a retry can.
    if (::faccessat(rootFd, ".", X_OK, 0) != 0) {
        const QString reason = sysError();
        ::close(rootFd);
        return "cannot unlock the run folder: " + reason;
    }
    QString error;
    for (auto it = locked.begin(); it != locked.end(); ++it) {
        // Checked and restored through one descriptor: a link swapped in afterwards cannot redirect the chmod.
        const int fd = ::openat(rootFd, local(it.key()).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st {};
        if (fd < 0 || ::fstat(fd, &st) != 0 || quint64(st.st_ino) != it->inode || st.st_ctim.tv_sec != it->ctimeSec
            || st.st_ctim.tv_nsec != it->ctimeNsec || unsigned(st.st_mode & 07777) != it->mode) *tampered = true;
        if (fd < 0) continue;
        if (beforeChmod) beforeChmod(it.key());
        if (!chmodFd(fd, 0700)) error = "cannot unlock " + it.key() + ": " + sysError();
        ::close(fd);
    }
    locked.clear();
    ::close(rootFd);
    // The base folder must still be unlistable (other runs start concurrently, so its ctime is not compared).
    const QByteArray base = local(QFileInfo(root).absolutePath());
    struct stat st {};
    if (baseInode && (::lstat(base.constData(), &st) != 0 || quint64(st.st_ino) != baseInode || (st.st_mode & 07777) != BaseMode)) {
        *tampered = true;
        if (const int fd = openPath(QString::fromLocal8Bit(base)); fd >= 0) { chmodFd(fd, BaseMode); ::close(fd); }
    }
    baseInode = 0;
    return error;
}
QString PipelineWorkspace::taint(const QString &stage, const QString &agentId) const {
    static const QRegularExpression safe("^[A-Za-z0-9-]{1,80}$");
    if (!HandoffStore::Stages.contains(stage) || !safe.match(agentId).hasMatch()) return "invalid stage or agent id";
    const int rootFd = openDir(root);
    if (rootFd < 0) return "cannot open " + root;
    const QString dir = stage + ".tainted";
    openTree(rootFd, local(stage)); // moving a folder needs write permission on it
    QString error = makePrivateDir(rootFd, dir);
    const int taintFd = error.isEmpty() ? ::openat(rootFd, local(dir).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (error.isEmpty() && (taintFd < 0 || ::renameat(rootFd, local(stage).constData(), taintFd, local(agentId).constData()) != 0)) error = "cannot move the tainted " + stage + " workspace: " + sysError();
    if (error.isEmpty()) error = makePrivateDir(rootFd, stage);
    if (taintFd >= 0) ::close(taintFd);
    ::close(rootFd);
    return error;
}
QStringList PipelineWorkspace::firewall(const QString &stage, const QStringList &delivered) const {
    QSet<QString> forbidden, libraries; QStringList problems; // libraries: ELF files under research's .tmp/
    static const QRegularExpression scratch("(?:^|/)\\.tmp/");
    auto visit = [&](const QString &folder, auto file) {
        QList<QByteArray> unlisted;
        const QList<SafeFs::TreeEntry> entries = SafeFs::listTree(root + '/' + folder, &unlisted);
        for (const QByteArray &u : unlisted) problems << folder + (u.isEmpty() ? QString() : '/' + SafeFs::printableName(u)) + " is a folder the launcher cannot check";
        for (const SafeFs::TreeEntry &e : entries) file(e, SafeFs::printableName(e.rel), local(root + '/' + folder + '/') + e.rel);
    };
    for (const QString &folder : {QString("research"), QString("research.tainted")})
        visit(folder, [&](const SafeFs::TreeEntry &e, const QString &rel, const QByteArray &path) {
            if (!S_ISREG(e.mode) || e.size == 0) return;
            const QString h = hashPath(path);
            // research.tainted/<agent>/x was research/x. Only the launcher's own notes are exempt, by path and content.
            const QString was = "research/" + (folder == "research" ? rel : rel.section('/', 1));
            const bool note = (was == "research/BRIEF.md" || was == "research/REJECTED.txt") && placed.contains(was, h);
            if (h.isEmpty()) problems << folder + '/' + rel + " cannot be read for checking";
            else if (!note) (rel.contains(scratch) && readPath(path, 4) == "\x7f" "ELF" ? libraries : forbidden) << h;
        });
    QString error;
    for (const auto &r : HandoffStore::releases(root, &error)) if (r.from == "research") forbidden << r.sha256;
    if (!error.isEmpty()) problems << error;
    visit(stage, [&](const SafeFs::TreeEntry &e, const QString &rel, const QByteArray &path) {
        if (!SafeFs::roundTrips(e.rel)) problems << rel + " has a name that is not plain UTF-8";
        if (S_ISDIR(e.mode)) return;
        if (!S_ISREG(e.mode)) { problems << rel + " is not a regular file or folder"; return; }
        if (rel.startsWith("inputs/") && !delivered.contains(rel.mid(7))) problems << rel + " was not delivered by the launcher";
        if (e.size == 0) return; // every empty file has the same hash
        const QString h = hashPath(path);
        if (h.isEmpty()) { problems << rel + " cannot be read for checking"; return; }
        // CLIs unpack the same native libraries into every stage's .tmp/; a copy anywhere else counts.
        if (forbidden.contains(h) || (libraries.contains(h) && !rel.contains(scratch))) { problems << rel + " is a copy of research material"; return; }
        if (e.size > MaxScanned) { problems << rel + " is too large to check for raw trace records"; return; }
        if (!HandoffCheck::rawTraceObjects(QString::fromUtf8(readPath(path, MaxScanned))).isEmpty()) problems << rel + " contains raw trace records";
    });
    return problems;
}
QList<qint64> PipelineWorkspace::processesUsing(const QString &dir) {
    QList<qint64> pids;
    const QString canonical = QFileInfo(dir).canonicalFilePath();
    if (canonical.isEmpty()) return pids;
    auto inside = [&](const QString &p) { return p == canonical || p.startsWith(canonical + '/'); };
    for (const QString &pid : QDir("/proc").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool numeric = false; const qint64 n = pid.toLongLong(&numeric);
        if (!numeric || n == ::getpid()) continue;
        bool hit = inside(QFileInfo("/proc/" + pid + "/cwd").symLinkTarget());
        for (const QString &fd : hit ? QStringList() : QDir("/proc/" + pid + "/fd").entryList(QDir::System | QDir::NoDotAndDotDot))
            if (inside(QFileInfo("/proc/" + pid + "/fd/" + fd).symLinkTarget())) { hit = true; break; }
        if (hit) pids << n;
    }
    return pids;
}
int PipelineWorkspace::holdRunLock() const {
    const int fd = ::open(local(root + ".lock").constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) { ::close(fd); return -1; }
    return fd;
}
QStringList PipelineWorkspace::recover(const QString &base, const std::function<void(const QString &)> &beforeChmod) {
    QStringList restored;
    const int baseFd = openPath(base);
    if (baseFd < 0) return restored;
    if (!chmodFd(baseFd, 0700)) { ::close(baseFd); return restored; } // listable only for this scan
    const QFileInfoList runs = QDir(base).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    chmodFd(baseFd, BaseMode);
    ::close(baseFd);
    for (const QFileInfo &run : runs) {
        struct stat st {};
        if (::lstat(local(run.filePath()).constData(), &st) != 0) continue;
        // 0700: a launcher that stopped while unlocking leaves the root open and folders inside it still locked.
        const bool halfway = (st.st_mode & 07777) == 0700 && !run.fileName().contains(".closed-");
        if ((st.st_mode & 07777) != 0100 && !halfway) continue;
        PipelineWorkspace probe; probe.root = run.filePath();
        const int lock = probe.holdRunLock(); // held by a live run, possibly in another launcher process
        if (lock < 0) continue;
        PipelineWorkspace ws; ws.root = run.filePath();
        // A stage agent of a crashed launcher may still be running: leave that run locked.
        if (!processesUsing(ws.root).isEmpty()) { ::close(lock); continue; }
        const int rootFd = openPath(ws.root);
        if (rootFd < 0) continue;
        if (halfway) {
            const QStringList names = lockable(rootFd);
            if (std::none_of(names.begin(), names.end(), [&](const QString &n) { struct stat child {}; return ::fstatat(rootFd, local(n).constData(), &child, AT_SYMLINK_NOFOLLOW) == 0 && (child.st_mode & 07777) == 0; })) { ::close(rootFd); ::close(lock); continue; }
        }
        chmodFd(rootFd, 0700);
        for (const QString &name : lockable(rootFd)) {
            if (beforeChmod) beforeChmod(name);
            const int fd = ::openat(rootFd, local(name).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0) { chmodFd(fd, 0700); ::close(fd); }
        }
        ::close(rootFd);
        HandoffStore::appendEvent(ws.root, "INTERRUPTED", {{"reason", "the launcher stopped while a stage was running; modes restored"}});
        restored << ws.root;
        ::close(lock);
    }
    return restored;
}
