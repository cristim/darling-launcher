// SPDX-License-Identifier: GPL-3.0-or-later
#include "libraries.h"
#include "nightly_fixture.h"
#include "prefixcli.h"
#include "prefixplan.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDirIterator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QtTest>
#include <sys/file.h>
#include <sys/xattr.h>

using namespace PrefixPlan;
using Manifest::Entry;

namespace {
constexpr quint32 kFile = S_IFREG | 0644, kDir = S_IFDIR | 0755, kLink = S_IFLNK | 0777, kWhiteout = S_IFCHR;
// content is what was hashed, or a link's target.
Entry entry(const QByteArray &path, quint32 mode, const QByteArray &content = {}) {
    Entry e;
    e.path = path;
    e.mode = mode;
    (S_ISLNK(mode) ? e.target : e.sha256) = content;
    return e;
}
Result run(const Runtime &from, const Runtime &to, const QVector<Entry> &entries, const Imports &imports = {},
           bool markersReadable = true, qint64 limit = 1000, std::function<bool(const Entry &)> generated = {}) {
    Table table(from, to, imports, markersReadable, limit, std::move(generated));
    for (const Entry &e : entries) table.add(e);
    return table.finish();
}
// "path:rule" of each item.
QStringList rows(const QVector<Item> &items) {
    QStringList out;
    for (const Item &item : items) out << QString::fromUtf8(item.path) + ':' + QString::number(int(item.rule));
    return out;
}

const char *const kOld = "nightly-20261220-aaaaaaaaaa", *const kNew = "nightly-20261221-bbbbbbbbbb";
QString home(const QString &below) { return QDir::homePath() + '/' + below; }
QString runtime(const QString &id) { return home(".darling-launcher/runtimes/" + id); }
QString shippedFile(const QString &id, const QString &path) { return runtime(id) + "/opt/darling/libexec/darling/" + path; }

// An installed nightly with these files, its manifest and the digest in its receipt.
bool install(const QString &id, const QMap<QString, QByteArray> &files, const QMap<QString, QString> &links = {}) {
    // A plan must run nothing: either program of a nightly leaves this file behind.
    const QByteArray called = "#!/bin/sh\n# userns_allowed\n: > '" + QFile::encodeName(home("was-run")) + "'\n";
    makeNightly(called, id);
    if (!writeFile(runtime(id) + "/opt/darling/bin/darlingserver", called, true)) return false;
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        if (!writeFile(shippedFile(id, it.key()), it.value())) return false;
    for (auto it = links.cbegin(); it != links.cend(); ++it) {
        const QString link = shippedFile(id, it.key());
        if (!QDir().mkpath(QFileInfo(link).absolutePath()) || !QFile::link(it.value(), link)) return false;
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    QString error;
    const auto scan = [&](const Manifest::Sink &add) {
        QVector<Manifest::Problem> problems;
        const auto take = [&](const Manifest::Entry &e) { digest.addData(Manifest::shipped(e)); return add(e); };
        return Manifest::scan(shippedFile(id, {}), {}, take, &problems, &error);
    };
    return Manifest::save(home(".darling-launcher/runtimes"), id + ".manifest", scan, &error)
           && writeFile(runtime(id) + "/nightly-receipt.json", "{\"manifest_sha256\":\"" + digest.result().toHex() + "\"}");
}
QString recordFile() {
    const QDir records(home(".darling-launcher/prefix-records"));
    return records.filePath(records.entryList(QDir::Files).value(0));
}
QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
bool amendRecord(const QString &key, const QJsonValue &value) {
    QJsonObject record = QJsonDocument::fromJson(read(recordFile())).object();
    record.insert(key, value);
    return writeFile(recordFile(), QJsonDocument(record).toJson());
}
// Everything below $HOME: what it is, what it holds and when it was last changed.
QMap<QByteArray, QByteArray> snapshot() {
    QMap<QByteArray, QByteArray> out;
    QStringList paths{QDir::homePath()};
    QDirIterator walk(QDir::homePath(), QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (walk.hasNext()) paths << walk.next();
    for (const QString &path : std::as_const(paths)) {
        struct stat st {};
        ::lstat(QFile::encodeName(path).constData(), &st);
        QByteArray what = QByteArray::number(st.st_mode) + ' ' + QByteArray::number(qint64(st.st_mtim.tv_sec)) + '.'
                          + QByteArray::number(qint64(st.st_mtim.tv_nsec)) + ' ' + QByteArray::number(qint64(st.st_ctim.tv_sec)) + '.'
                          + QByteArray::number(qint64(st.st_ctim.tv_nsec)) + ' ';
        if (S_ISREG(st.st_mode)) what += read(path);
        out.insert(QFile::encodeName(path), what);
    }
    return out;
}
int cli(const QStringList &args, QString *out, QString *err) {
    out->clear();
    err->clear();
    QTextStream o(out), e(err);
    // The host's own processes stay out of the running check.
    const PrefixState::ProcFs real = PrefixState::systemProcFs();
    const auto restore = qScopeGuard([&] { PrefixState::systemProcFs() = real; });
    PrefixState::systemProcFs().procRoot = home("proc");
    return prefixMain(args, o, e);
}
}

class PrefixPlanTest : public QObject {
    Q_OBJECT
    QString prefix;
    PrefixState::ProcFs procFs;
    Request request() {
        Request r{prefix, {}, kNew};
        r.procFs = &procFs;
        return r;
    }
private slots:
    // A prefix last started by the old nightly: a stale copy, a changed file and the user's own.
    void init() {
        QDir(home(".darling-launcher")).removeRecursively();
        QDir(home("p")).removeRecursively();
        QDir(home("p.workdir")).removeRecursively();
        QDir(home("proc")).removeRecursively();
        QFile::remove(home("was-run"));
        QVERIFY(QDir().mkpath(home("proc")));
        procFs.procRoot = home("proc");
        QVERIFY(install(kOld, {{"usr/lib/stale.dylib", "old"}, {"usr/lib/changed.dylib", "old"}, {"top", "old"}}));
        QVERIFY(install(kNew, {{"usr/lib/stale.dylib", "new"}, {"usr/lib/changed.dylib", "new"}, {"top", "new"}}));
        prefix = home("p");
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        for (const char *name : {"usr/lib/stale.dylib", "usr/lib/changed.dylib", "top"})
            QVERIFY(writeFile(prefix + '/' + name, "old"));
        QVERIFY(writeFile(prefix + "/usr/lib/changed.dylib", "mine"));
        QVERIFY(writeFile(prefix + "/Users/u/notes", "mine"));
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(NightlyRuntime::launcherPath(runtime(kOld)), prefix, &error), qPrintable(error));
    }
    void planReadsTheRecordAndChangesNothing() {
        QVERIFY(amendRecord("never_setuid", true));
        QVERIFY(writeFile(prefix + "/.darling-launcher/lock", ""));
        const auto before = snapshot();
        QString out, err;
        QCOMPARE(cli({"plan", prefix, "--to", kNew, "--json"}, &out, &err), 0);
        QCOMPARE(cli({"plan", prefix, "--to", kNew}, &out, &err), 0);
        QCOMPARE(snapshot(), before);
        QVERIFY2(out.contains("from: " + QString(kOld)) && out.contains("overlay feature history: not verifiable")
                     && out.contains("2 to move, 1 blocking") && out.contains("usr/lib/stale.dylib\t(stale)")
                     && out.contains("usr/lib/changed.dylib\t(changed-system-file)") && out.contains("Users/u/notes\t(unknown)"),
                 qPrintable(out));
        // Without a lock file none is made.
        QVERIFY(QDir(prefix + "/.darling-launcher").removeRecursively());
        const auto bare = snapshot();
        QCOMPARE(cli({"plan", prefix, "--to", kNew}, &out, &err), 0);
        QCOMPARE(snapshot(), bare);
        QVERIFY(!QFile::exists(home("was-run")));
        QVERIFY(!read("/proc/self/mountinfo").contains(QFile::encodeName(QDir::homePath())));
    }
    void aPrefixThatANightlyInitializedNeedsNoHoldingBack() {
        QVERIFY(QFile::remove(recordFile()));
        QVERIFY(QDir(prefix).removeRecursively());
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(NightlyRuntime::launcherPath(runtime(kOld)), prefix, &error), qPrintable(error));
        QVERIFY(QDir().mkpath(prefix + "/private/etc"));
        for (const char *name : {"usr/lib/stale.dylib", "top"}) QVERIFY(writeFile(prefix + '/' + name, "old"));
        Plan plan;
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QVERIFY(plan.markersReadable);
        QCOMPARE(rows(plan.result.moves), QStringList({"top:10", "usr/lib/stale.dylib:10"}));
    }
    void staleCopiesBelowADirectoryNeedProofAboutMarkers() {
        Plan plan;
        QString error;
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QVERIFY(!plan.markersReadable);
        QCOMPARE(rows(plan.result.moves), QStringList({"top:10"}));
        QCOMPARE(rows(plan.result.blocking), QStringList({"usr/lib/changed.dylib:12", "usr/lib/stale.dylib:10"}));
        QString out, err;
        QCOMPARE(cli({"plan", prefix, "--to", kNew}, &out, &err), 0);
        QVERIFY2(out.contains("overlay opaque markers: unknown") && out.contains("stale, overlay markers unknown"), qPrintable(out));
    }
    void importedFilesAreKept() {
        QVERIFY(writeFile(prefix + "/Applications/A.app/Contents/x", "a"));
        QVERIFY(writeFile(prefix + "/.darling-launcher/catalog.json", "{\"apps\":[{\"bundle\":\"Applications/A.app\"}]}"));
        QString error;
        const QString name = "/usr/lib/stale.dylib";
        QVERIFY2(Libraries::save(prefix, {true, {{name, Libraries::idFor(name), true, {"fixture", {}, {}, QString(64, 'a')}}}}, &error),
                 qPrintable(error));
        Plan plan;
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QCOMPARE(plan.result.counts[int(Rule::Import)], 4); // the bundle, its folder, its file and the library
        QVERIFY(rows(plan.result.kept).contains("usr/lib/stale.dylib:2"));
    }
    // The window records what it imports for an app in that app's chain, not in libraries.json.
    void librariesOfTheWindowsChainAreImports() {
        const QString x = "System/Library/Frameworks/X.framework/";
        QVERIFY(install(kNew, {{x + "Versions/A/X", "shipped"}}, {{x + "Empty", "Versions"}}));
        QVERIFY(writeFile(prefix + '/' + x + "Versions/A/X", "imported"));
        QVERIFY(QDir().mkpath(prefix + '/' + x + "Empty/sub"));
        QVERIFY(writeFile(prefix + "/.darling-launcher/catalog.json",
                          "{\"apps\":[{\"bundle\":\"Applications/A.app\",\"chain\":[{\"library\":\"/" + x.toUtf8() + "Versions/A/X\"}]}]}"));
        QVERIFY(amendRecord("never_setuid", true));
        Plan plan;
        QString error;
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QCOMPARE(rows(plan.result.blocking), QStringList({"usr/lib/changed.dylib:12"}));
        QCOMPARE(rows(plan.result.moves), QStringList({"top:10", "usr/lib/stale.dylib:10"}));
        QCOMPARE(plan.result.counts[int(Rule::Import)], 6); // the framework and all below it
    }
    void aRecordThatNamesNoNightlyIsShownAndVouchesForNothing_data() {
        QTest::addColumn<QByteArray>("written");
        QTest::addColumn<QString>("holds");
        QTest::addColumn<QString>("refusal");
        QTest::newRow("foreign") << QByteArray(R"({"launcher":"/usr/local/bin/darling","never_setuid":true})")
                                 << "/usr/local/bin/darling" << "names /usr/local/bin/darling, which is no nightly";
        QTest::newRow("damaged") << QByteArray("{") << "a damaged record" << "is damaged";
        QTest::newRow("no launcher") << QByteArray(R"({"never_setuid":true})") << "a damaged record" << "is damaged";
    }
    void aRecordThatNamesNoNightlyIsShownAndVouchesForNothing() {
        QFETCH(QByteArray, written);
        QFETCH(QString, holds);
        QFETCH(QString, refusal);
        QVERIFY(writeFile(recordFile(), written));
        Request r = request();
        Plan plan;
        QString error;
        QVERIFY(!make(r, &plan, &error));
        QVERIFY2(error.contains(refusal) && error.contains("--from"), qPrintable(error));
        r.from = kOld;
        QVERIFY2(make(r, &plan, &error), qPrintable(error));
        QVERIFY(!plan.markersReadable);
        QCOMPARE(rows(plan.result.moves), QStringList({"top:10"}));
        QString out, err;
        QCOMPARE(cli({"plan", prefix, "--to", kNew, "--from", kOld}, &out, &err), 0);
        QVERIFY2(out.contains("from: " + QString(kOld) + " (from --from)\n") && out.contains("the record of the prefix holds: " + holds),
                 qPrintable(out));
        QCOMPARE(cli({"plan", prefix, "--to", kNew, "--from", kOld, "--json"}, &out, &err), 0);
        const QJsonObject data = QJsonDocument::fromJson(out.toUtf8()).object()["data"].toObject();
        QCOMPARE(data["from"].toString(), kOld);
        QCOMPARE(data["record_holds"].toString(), holds);
    }
    void countsAddUpInEntries_data() {
        QTest::addColumn<bool>("proven");
        QTest::addColumn<int>("moved");
        QTest::addColumn<int>("blocking");
        QTest::addColumn<int>("held");
        QTest::newRow("held back") << false << 1 << 6 << 4;
        QTest::newRow("proven") << true << 5 << 2 << 0;
    }
    void countsAddUpInEntries() {
        QFETCH(bool, proven);
        QFETCH(int, moved);
        QFETCH(int, blocking);
        QFETCH(int, held);
        QVERIFY(install(kOld, {{"usr/d/a/b/f", "old"}}));
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(NightlyRuntime::launcherPath(runtime(kOld)), prefix, &error), qPrintable(error));
        QVERIFY(install(kNew, {}, {{"usr/d", "lib"}, {"usr/e", "lib"}}));
        QVERIFY(QDir().mkpath(prefix + "/usr/d/a/b"));
        QVERIFY(writeFile(prefix + "/usr/e/mine", "u"));
        if (proven) QVERIFY(amendRecord("never_setuid", true));
        QString out, err;
        QCOMPARE(cli({"plan", prefix, "--to", kNew, "--json"}, &out, &err), 0);
        const QJsonObject summary = QJsonDocument::fromJson(out.toUtf8()).object()["data"].toObject()["summary"].toObject();
        QCOMPARE(summary["move"].toInt(), moved);
        QCOMPARE(summary["blocking"].toInt(), blocking);
        QCOMPARE(summary["held_for_markers"].toInt(), held);
        QCOMPARE(summary["by_reason"].toObject()["empty-tree"].toInt(), 3);
        QCOMPARE(summary["scanned"].toInt(), moved + blocking + summary["kept"].toInt());
        int byReason = 0;
        const QJsonObject reasons = summary["by_reason"].toObject();
        for (const QJsonValue &count : reasons) byReason += count.toInt();
        QCOMPARE(byReason, summary["scanned"].toInt());
    }
    void whatChangesWhileThePlanIsMadeRefuses_data() {
        QTest::addColumn<QString>("how");
        QTest::addColumn<QString>("expected");
        QTest::newRow("started before the scan") << "before" << "running or starting";
        QTest::newRow("started during the scan") << "during" << "running or starting";
        QTest::newRow("old manifest written again") << kOld << "installed anew while";
        QTest::newRow("new manifest written again") << kNew << "installed anew while";
    }
    void whatChangesWhileThePlanIsMadeRefuses() {
        QFETCH(QString, how);
        QFETCH(QString, expected);
        Request r = request();
        r.atScan = [&](bool scanned) {
            const QString pid = prefix + "/.init.pid";
            // Gone again after the scan, so only a check before it can see it.
            if (how == "before") scanned ? void(QFile::remove(pid)) : void(writeFile(pid, "x"));
            if (how == "during" && scanned) writeFile(pid, "x");
            if (how.startsWith("nightly-") && scanned) {
                const QString manifest = runtime(how) + ".manifest";
                writeFile(manifest + ".new", read(manifest));
                ::rename(QFile::encodeName(manifest + ".new").constData(), QFile::encodeName(manifest).constData());
            }
        };
        Plan plan;
        QString error;
        QVERIFY(!make(r, &plan, &error));
        QVERIFY2(error.contains(expected), qPrintable(error));
    }
    void namesAreSafeToPrintAndExactInJson() {
        const QByteArray name = "bad\n\x1b[31m\xff 100%";
        QFile file(QFile::decodeName(QFile::encodeName(prefix) + '/' + "plain"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        QCOMPARE(::rename(QFile::encodeName(prefix + "/plain").constData(), (QFile::encodeName(prefix) + '/' + name).constData()), 0);
        // Not every Qt can remove a name that is no UTF-8, and init() starts from an empty prefix.
        const auto tidy = qScopeGuard([&] { ::unlink((QFile::encodeName(prefix) + '/' + name).constData()); });
        QString out, err;
        QCOMPARE(cli({"plan", prefix, "--to", kNew}, &out, &err), 0);
        for (const QChar c : std::as_const(out)) QVERIFY2(c == '\n' || c == '\t' || (c >= ' ' && c < QChar(127)), qPrintable(out));
        QCOMPARE(cli({"plan", prefix, "--to", kNew, "--json"}, &out, &err), 0);
        QList<QByteArray> paths;
        for (const QJsonValue &item : QJsonDocument::fromJson(out.toUtf8()).object()["data"].toObject()["keep"].toArray())
            paths << QByteArray::fromPercentEncoding(item.toObject()["path"].toString().toLatin1());
        QVERIFY(paths.contains(name));
    }
    void fromIsNeededOnlyWhenNothingRecordsIt() {
        Plan plan;
        QString error;
        Request r = request();
        r.from = kNew;
        QVERIFY(!make(r, &plan, &error));
        QVERIFY2(error.contains("records " + QString(kOld)), qPrintable(error));
        QVERIFY(QFile::remove(recordFile()));
        QVERIFY(!make(request(), &plan, &error));
        QVERIFY2(error.contains("--from"), qPrintable(error));
        r.from = kOld;
        QVERIFY2(make(r, &plan, &error), qPrintable(error));
        // A runtime that is no nightly is as good as no record.
        QVERIFY(NightlyRuntime::recordRuntime("/usr/local/bin/darling", prefix, &error));
        QVERIFY(!make(request(), &plan, &error));
        QVERIFY2(make(r, &plan, &error), qPrintable(error));
    }
    void aRemovedOldNightlyIsJudgedByItsManifest() {
        QVERIFY(QDir(runtime(kOld)).removeRecursively());
        Plan plan;
        QString error;
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QCOMPARE(rows(plan.result.moves), QStringList({"top:10"}));
        // A nightly that is gone vouches for nothing below a directory.
        QVERIFY(amendRecord("never_setuid", true));
        QVERIFY2(make(request(), &plan, &error), qPrintable(error));
        QVERIFY(!plan.markersReadable);
        // Without the digest of the record nothing says the manifest is the right one.
        QVERIFY(amendRecord("runtime_manifest", QJsonValue::Undefined));
        QVERIFY(!make(request(), &plan, &error));
        QVERIFY2(error.contains("no file manifest"), qPrintable(error));
    }
    void refuses_data() {
        QTest::addColumn<QString>("how");
        QTest::addColumn<QString>("expected");
        const std::pair<const char *, const char *> cases[] = {
            {"running", "running or starting"}, {"starting", "running or starting"}, {"journal", "did not finish"},
            {"locked", "is changing this prefix"}, {"uninitialized", "Not an initialized"}, {"relative", "Not an initialized"},
            {"copy", "records copy"}, {"fuse", "records fuse-overlayfs"}, {"mode-link", "cannot be read"},
            {"forced-copy", "DARLING_NOOVERLAYFS"}, {"index", "index was used"}, {"redirect", "overlay feature"},
            {"metacopy", "overlay feature"}, {"foreign-owner", "Not owned by this user"}, {"unreadable", "could not be read"},
            {"full", "are free"}, {"catalog", "imported apps is damaged"}, {"libraries", "imported libraries"},
            {"old-no-manifest", "no file manifest"}, {"new-no-manifest", "no file manifest"}, {"version", "Unknown manifest version"},
            {"old-changed", "cannot be relied on"}, {"new-changed", "cannot be relied on"}, {"reinstalled", "installed anew"},
            {"new-missing", "is not installed"}, {"not-a-nightly", "is not the id"},
            {"same-nightly", "nothing to update"}, {"chain-object", "imported apps is damaged"},
            {"chain-empty-step", "imported apps is damaged"}, {"chain-relative", "imported apps is damaged"},
            {"chain-outside", "imported apps is damaged"}};
        for (const auto &[how, expected] : cases) QTest::newRow(how) << how << expected;
    }
    void refuses() {
        QFETCH(QString, how);
        QFETCH(QString, expected);
        Request r = request();
        SafeFs::Fd lock;
        QString error;
        const auto env = qScopeGuard([&] {
            qunsetenv("DARLING_NOOVERLAYFS");
            QFile::setPermissions(prefix + "/Users/u/notes", QFile::ReadOwner | QFile::WriteOwner);
        });
        if (how == "running") QVERIFY(writeFile(prefix + "/.init.pid", "x"));
        if (how == "starting")
            QVERIFY(writeFile(home("proc/7/comm"), "darling\n") && writeFile(home("proc/7/environ"), "DPREFIX=" + prefix.toUtf8()));
        if (how == "journal") QVERIFY(writeFile(prefix + "/.darling-launcher/updates/1/journal.json", "{\"state\":\"applying\"}"));
        if (how == "locked") QVERIFY((lock.fd = SafeFs::lockFile(prefix, ".darling-launcher/lock", 0755, &error)) >= 0);
        if (how == "uninitialized") QVERIFY(QDir(prefix + "/private").removeRecursively());
        if (how == "relative") r.prefix = "p";
        if (how == "copy") QVERIFY(writeFile(prefix + "/.darling-fsmode", "copy\n"));
        if (how == "fuse") QVERIFY(writeFile(prefix + "/.darling-fsmode", "fuse-overlayfs\n"));
        if (how == "mode-link") QVERIFY(QFile::link("top", prefix + "/.darling-fsmode"));
        if (how == "forced-copy") qputenv("DARLING_NOOVERLAYFS", "1");
        if (how == "index") QVERIFY(QDir().mkpath(prefix + ".workdir/private/index"));
        if (how == "redirect" || how == "metacopy")
            QCOMPARE(::setxattr(QFile::encodeName(prefix + "/usr").constData(), ("user.overlay." + how).toLatin1().constData(), "x", 1, 0), 0);
        if (how == "foreign-owner") r.uid += 1;
        if (how == "unreadable") QVERIFY(QFile::setPermissions(prefix + "/Users/u/notes", {}));
        if (how == "full") r.minFreeBytes = std::numeric_limits<qint64>::max();
        if (how == "catalog") QVERIFY(writeFile(prefix + "/.darling-launcher/catalog.json", "{"));
        if (how == "libraries") QVERIFY(writeFile(prefix + "/.darling-launcher/libraries.json", "{"));
        if (how == "old-no-manifest") QVERIFY(QFile::remove(runtime(kOld) + ".manifest"));
        if (how == "new-no-manifest") QVERIFY(QFile::remove(runtime(kNew) + ".manifest"));
        if (how == "version") {
            const QByteArray manifest = read(runtime(kOld) + ".manifest").replace("\"version\":1", "\"version\":2");
            QVERIFY(writeFile(runtime(kOld) + ".manifest", manifest));
        }
        if (how == "old-changed") QVERIFY(writeFile(shippedFile(kOld, "top"), "edited"));
        if (how == "new-changed") QVERIFY(writeFile(shippedFile(kNew, "top"), "edited"));
        if (how == "reinstalled") QVERIFY(amendRecord("runtime_manifest", QString(64, 'a')));
        if (how == "new-missing") r.to = "nightly-20261222-cccccccccc";
        if (how == "not-a-nightly") r.to = "../x";
        if (how == "same-nightly") r.to = kOld;
        const auto chain = [&](const QByteArray &value) {
            return writeFile(prefix + "/.darling-launcher/catalog.json", "{\"apps\":[{\"bundle\":\"Applications/A.app\",\"chain\":" + value + "}]}");
        };
        if (how == "chain-object") QVERIFY(chain("{}"));
        if (how == "chain-empty-step") QVERIFY(chain("[{}]"));
        if (how == "chain-relative") QVERIFY(chain("[{\"library\":\"usr/lib/a.dylib\"}]"));
        if (how == "chain-outside") QVERIFY(chain("[{\"library\":\"/usr/../a.dylib\"}]"));
        // uid only stands in for the owner of the entries, so the work folder must not be looked at first.
        Plan plan;
        QVERIFY(!make(r, &plan, &error));
        QVERIFY2(error.contains(expected), qPrintable(error));
    }
    void commandLine() {
        QString out, err;
        for (const QStringList &bad : {QStringList{}, {"plan"}, {"plan", prefix}, {"plan", prefix, "--to"},
                                       {"apply", prefix, "--to", kNew}, {"plan", prefix, "extra", "--to", kNew}})
            QCOMPARE(cli(bad, &out, &err), 2);
        QCOMPARE(cli({"plan", home("none"), "--to", kNew, "--json"}, &out, &err), 3);
        QVERIFY2(out.contains("\"code\":\"refused\""), qPrintable(out));
        QCOMPARE(cli({"plan", home("no\x1b[31mne"), "--to", kNew}, &out, &err), 3);
        QVERIFY2(err.contains("no?[31mne") && !err.contains(QChar(27)), qPrintable(err));
        // The launcher hands `prefix` to this command.
        QProcess process;
        process.start(LAUNCHER_BIN, {"--headless", "prefix", "plan"});
        QVERIFY(process.waitForFinished());
        QCOMPARE(process.exitCode(), 2);
        QVERIFY(process.readAllStandardError().contains("prefix plan <prefix> --to ID"));
    }
    void plan_exempts_var_tmp() {
        const Runtime to{{"var", {kLink, "private/var"}}, {"tmp", {kLink, "private/tmp"}}};
        const Result result = run({}, to, {entry("tmp", kDir), entry("var", kFile, "mine")});
        QCOMPARE(result.counts[int(Rule::VarTmp)], 2);
        QCOMPARE(rows(result.blocking) + rows(result.moves), QStringList());
    }
    void plan_import_equal_old_kept() {
        const Runtime from{{"usr/lib/a.dylib", {kFile, "old"}}}, to{{"usr/lib/a.dylib", {kFile, "new"}}};
        const Result result = run(from, to, {entry("Applications/A.app", kDir), entry("Applications/A.app/x", kFile, "u"),
                                             entry("usr/lib/a.dylib", kFile, "old")},
                                  {{"Applications/A.app"}, {"usr/lib/a.dylib"}});
        QCOMPARE(result.counts[int(Rule::Import)], 3);
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
        QCOMPARE(rows(result.kept), QStringList({"usr/lib/a.dylib:2"})); // reported: the new runtime ships it
        QVERIFY(result.kept.first().newShips);
    }
    void plan_never_moves_new_identical() {
        const Runtime both{{"f", {kFile, "x"}}, {"l", {kLink, "t"}}};
        const Result result = run(both, both, {entry("f", kFile, "x"), entry("l", kLink, "t")});
        QCOMPARE(rows(result.kept), QStringList({"f:3", "l:3"}));
        QCOMPARE(rows(result.moves), QStringList());
    }
    void plan_opaque_untouched() {
        const Runtime from{{"d/f", {kFile, "old"}}}, to{{"d", {kDir, {}}}, {"d/f", {kFile, "new"}}, {"d/g", {kFile, "n"}}};
        Entry d = entry("d", kDir);
        d.overlay.insert("opaque", "y");
        const Result result = run(from, to, {d, entry("d/f", kFile, "old"), entry("d/g", kFile, "mine"), entry("e", kFile, "u")});
        QCOMPARE(rows(result.kept), QStringList({"d/f:4", "d/g:4", "e:13"}));
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    void plan_launcher_files_not_blocking() {
        Runtime runtime;
        QVector<Entry> entries;
        for (const char *path : {"Library/Preferences/.GlobalPreferences.plist", "private/etc/group", "private/etc/master.passwd", "private/etc/passwd"}) {
            runtime.insert(path, {kFile, "shipped"});
            entries << entry(path, kFile, "written");
        }
        const Result result = run(runtime, runtime, entries);
        QCOMPARE(result.counts[int(Rule::LauncherFile)], 4);
        QCOMPARE(result.kept.size(), 4);
        QCOMPARE(rows(result.blocking), QStringList());
    }
    // What a measured start leaves over shipped paths: never in the way.
    void plan_start_written_not_blocking() {
        const QByteArray anchors = "System/Library/Security/Certificates.bundle/Contents/Resources/";
        const QByteArray version = "System/Library/CoreServices/SystemVersion";
        const Runtime from{{"private/etc/ssl/cert.pem", {kFile, "old"}}, {anchors + "certsIndex.data", {kFile, "old"}},
                           {anchors + "certsTable.data", {kFile, "old"}}, {version + ".plist", {kFile, "old"}},
                           {version + "Compat.plist", {kFile, "old"}}, {"private/var/run/syslog", {kLink, "t"}},
                           {"private/var/run/gone", {kLink, "t"}}, {"private/var/run/folder", {kLink, "t"}},
                           {"private/var/run/hidden", {kDir, {}}}};
        Runtime to = from;
        for (auto &shipped : to)
            if (shipped.mode == kFile) shipped.content = "new";
        const QVector<Entry> entries{entry(version + ".plist", kFile, "written"), entry(version + "Compat.plist", kWhiteout),
                                     entry(anchors + "certsIndex.data", kFile, "written"),
                                     entry(anchors + "certsTable.data", kFile, "written"),
                                     entry("private/etc/ssl/cert.pem", kFile, "written"), entry("private/var/run/folder", kDir),
                                     entry("private/var/run/folder/in", kFile, "u"), entry("private/var/run/gone", kWhiteout),
                                     entry("private/var/run/hidden", kFile, "u"), entry("private/var/run/syslog", S_IFSOCK)};
        const auto marked = [](const Entry &e) { return e.path == "private/etc/ssl/cert.pem"; };
        const Result result = run(from, to, entries, {}, true, 1000, marked);
        QCOMPARE(rows(result.blocking) + rows(result.moves), QStringList());
        QCOMPARE(result.counts[int(Rule::LauncherFile)], 10);
        // Without proof about opaque markers as well.
        QCOMPARE(rows(run(from, to, entries, {}, false, 1000, marked).blocking), QStringList());
    }
    // A copy of the old runtime's file is stale there as anywhere, so that the new one's shows.
    void oldCopiesAtRewrittenPathsAreStale() {
        const QByteArray anchors = "System/Library/Security/Certificates.bundle/Contents/Resources/";
        const QByteArray version = "System/Library/CoreServices/SystemVersion";
        Runtime from, to;
        QVector<Entry> entries;
        for (const QByteArray &path : {version + ".plist", version + "Compat.plist", anchors + "certsIndex.data",
                                       anchors + "certsTable.data", QByteArray("private/etc/ssl/cert.pem")}) {
            from.insert(path, {kFile, "old"});
            to.insert(path, {kFile, "new"});
            entries << entry(path, kFile, "old");
        }
        const Result result = run(from, to, entries, {}, true, 1000, [](const Entry &) { return true; });
        QCOMPARE(result.counts[int(Rule::Stale)], 5);
        QCOMPARE(result.moves.size(), 5);
    }
    // Everything next to those paths is judged as before.
    void onlyWhatAStartWritesIsExempt_data() {
        QTest::addColumn<QByteArray>("path");
        QTest::addColumn<quint32>("mode");
        QTest::addColumn<bool>("marked");
        QTest::addColumn<int>("rule");
        const QByteArray cert = "private/etc/ssl/cert.pem";
        const QByteArray index = "System/Library/Security/Certificates.bundle/Contents/Resources/certsIndex.data";
        const QByteArray version = "System/Library/CoreServices/SystemVersion.plist";
        const auto row = [](const char *name, const QByteArray &path, quint32 mode, Rule rule, bool marked = true) {
            QTest::newRow(name) << path << mode << marked << int(rule);
        };
        row("below var, not var/run", "private/var/db/f", kFile, Rule::ChangedSystemFile);
        row("a name that begins alike", "private/var/running", kFile, Rule::ChangedSystemFile);
        row("the run folder itself", "private/var/run", kFile, Rule::ChangedSystemFile);
        row("a removal elsewhere", "private/var/db/f", kWhiteout, Rule::Whiteout);
        row("another cert.pem", "etc/ssl/cert.pem", kFile, Rule::ChangedSystemFile);
        row("cert.pem edited by hand", cert, kFile, Rule::ChangedSystemFile, false);
        row("a link for cert.pem", cert, kLink, Rule::ChangedSystemFile);
        row("a link for the index", index, kLink, Rule::ChangedSystemFile);
        row("a link for SystemVersion.plist", version, kLink, Rule::ChangedSystemFile);
        row("cert.pem removed", cert, kWhiteout, Rule::Whiteout);
        row("SystemVersion.plist removed", version, kWhiteout, Rule::Whiteout);
        row("a folder for cert.pem", cert, kDir, Rule::FilledDirectory);
    }
    void onlyWhatAStartWritesIsExempt() {
        QFETCH(QByteArray, path);
        QFETCH(quint32, mode);
        QFETCH(bool, marked);
        QFETCH(int, rule);
        const Runtime runtime{{path, {kFile, "shipped"}}};
        QVector<Entry> entries{entry(path, mode, "mine")};
        if (mode == kDir) entries << entry(path + "/mine", kFile, "u");
        const Result result = run(runtime, runtime, entries, {}, true, 1000, [marked](const Entry &) { return marked; });
        QCOMPARE(rows(result.blocking), QStringList({QString::fromUtf8(path) + ':' + QString::number(rule)}));
    }
    // A removal can also be a plain file with a mark.
    void aMarkedRemovalOfACertificateFileBlocks() {
        const Runtime runtime{{"private/etc/ssl/cert.pem", {kFile, "shipped"}}};
        Entry marked = entry("private/etc/ssl/cert.pem", kFile);
        marked.overlay.insert("whiteout", "y");
        const Result result = run(runtime, runtime, {marked}, {}, true, 1000, [](const Entry &) { return true; });
        QCOMPARE(rows(result.blocking), QStringList({"private/etc/ssl/cert.pem:6"}));
    }
    // The plan reads the marker from the prefix itself.
    void aCertPemIsExemptOnlyWithTheImportsMarker() {
        const QByteArray marker = "# Generated by darling-hostcerts-import from the host's certificate bundle.\n";
        const QString name = "private/etc/ssl/cert.pem", path = prefix + '/' + name;
        QVERIFY(QDir(home(".darling-launcher")).removeRecursively());
        QVERIFY(install(kOld, {{name, "old"}}) && install(kNew, {{name, "new"}}));
        QString error;
        QVERIFY2(NightlyRuntime::recordRuntime(NightlyRuntime::launcherPath(runtime(kOld)), prefix, &error), qPrintable(error));
        const auto blocked = [&](const QByteArray &content) {
            Plan plan;
            if (!writeFile(path, content) || !make(request(), &plan, &error)) return QStringList({error});
            return rows(plan.result.blocking);
        };
        QCOMPARE(blocked(marker + "host"), QStringList());
        QCOMPARE(blocked("mine\n" + marker), QStringList({name + ":12"}));
        QCOMPARE(blocked("#"), QStringList({name + ":12"}));

        QVERIFY(writeFile(path, marker));
        struct stat st;
        QCOMPARE(::lstat(QFile::encodeName(path).constData(), &st), 0);
        Entry e = entry(name.toUtf8(), st.st_mode);
        e.inode = st.st_ino;
        e.size = st.st_size;
        e.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
        e.ctimeNs = qint64(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec;
        QVERIFY(generatedCertPem(prefix, e));
        // Changed since the scan.
        for (qint64 Entry::*field : {&Entry::size, &Entry::mtimeNs, &Entry::ctimeNs}) {
            Entry other = e;
            other.*field += 1;
            QVERIFY(!generatedCertPem(prefix, other));
        }
        Entry other = e;
        other.inode += 1;
        QVERIFY(!generatedCertPem(prefix, other));
        // No link is followed, also not to a marked file.
        QVERIFY(QFile::rename(path, path + ".real") && QFile::link("cert.pem.real", path));
        QVERIFY(!generatedCertPem(prefix, e));
    }
    void plan_whiteout_blocks() {
        const Runtime runtime{{"f", {kFile, "x"}}};
        Entry marked = entry("g", kFile);
        marked.overlay.insert("whiteout", "y");
        const Result result = run(runtime, {{"f", {kFile, "x"}}, {"g", {kFile, "y"}}}, {entry("f", kWhiteout), marked, entry("h", kWhiteout)});
        QCOMPARE(rows(result.blocking), QStringList({"f:6", "g:6"}));
        QCOMPARE(rows(result.kept), QStringList({"h:13"}));
    }
    void plan_moves_empty_tree() {
        const Runtime from{{"d", {kDir, {}}}, {"d/a", {kDir, {}}}, {"d/a/b", {kDir, {}}}}, to{{"d", {kLink, "e"}}};
        const QVector<Entry> entries{entry("d", kDir), entry("d/a", kDir), entry("d/a/b", kDir), entry("z", kDir)};
        const Result result = run(from, to, entries);
        QCOMPARE(rows(result.moves), QStringList({"d:7"}));
        QCOMPARE(result.moves.first().entries, 3);
        QCOMPARE(result.scanned, 4);
        QCOMPARE(result.keptCount, 1);
        // Without proof that no directory is opaque, none is touched.
        const Result held = run(from, to, entries, {}, false);
        QCOMPARE(rows(held.moves), QStringList());
        QCOMPARE(rows(held.blocking), QStringList({"d:7"}));
        QVERIFY(held.blocking.first().markersUnknown);
        QVERIFY(!held.blocking.first().move); // what an apply would act on
        // A tree that holds an imported app, or an opaque directory, stays.
        QCOMPARE(rows(run(from, to, entries, {{"d/a/b"}, {}}).moves), QStringList());
        QVector<Entry> opaque = entries;
        opaque[1].overlay.insert("opaque", "y");
        QCOMPARE(rows(run(from, to, opaque).blocking), QStringList({"d:8"}));
    }
    // A folder the old runtime did not ship is nothing of Darling's to move, however empty.
    void emptyFoldersTheOldRuntimeDidNotShipBlock_data() {
        QTest::addColumn<QByteArray>("made");
        QTest::addColumn<quint32>("shippedAs");
        QTest::newRow("made by the user") << QByteArray("d/mine") << quint32(0);
        QTest::newRow("left by a removed import") << QByteArray("d/a/X.framework") << quint32(0);
        QTest::newRow("a file in the old runtime") << QByteArray("d/a") << kFile;
    }
    void emptyFoldersTheOldRuntimeDidNotShipBlock() {
        QFETCH(QByteArray, made);
        QFETCH(quint32, shippedAs);
        Runtime from{{"d", {kDir, {}}}};
        if (made != "d/a") from.insert("d/a", {kDir, {}});
        if (shippedAs) from.insert(made, {shippedAs, "x"});
        QVector<Entry> entries{entry("d", kDir)};
        if (made != "d/a") entries << entry("d/a", kDir);
        entries << entry(made, kDir);
        const Result result = run(from, {{"d", {kLink, "e"}}}, entries);
        QCOMPARE(rows(result.moves), QStringList());
        QCOMPARE(rows(result.blocking), QStringList({"d:8"}));
    }
    void plan_filled_dir_blocks() {
        const Runtime to{{"d", {kFile, "n"}}};
        const Result result = run({}, to, {entry("d", kDir), entry("d/a", kDir), entry("d/a/mine", kFile, "u"), entry("d/b", kDir)});
        QCOMPARE(rows(result.blocking), QStringList({"d:8"}));
        QCOMPARE(rows(result.moves), QStringList());
        QCOMPARE(rows(result.kept), QStringList({"d/a/mine:13"}));
        QCOMPARE(result.counts[int(Rule::Directory)], 2);
        QCOMPARE(result.scanned, 4);
        QCOMPARE(result.keptCount, 3);
    }
    void plan_mirrored_dir_kept() {
        const Runtime from{{"gone", {kFile, "o"}}}, to{{"d", {kDir, {}}}};
        const Result result = run(from, to, {entry("d", S_IFDIR | 0700), entry("gone", kDir), entry("mine", kDir)});
        QCOMPARE(result.counts[int(Rule::Directory)], 3);
        QCOMPARE(rows(result.moves) + rows(result.blocking) + rows(result.kept), QStringList());
    }
    void plan_moves_stale() {
        const Runtime from{{"d/f", {kFile, "old"}}, {"l", {kLink, "a"}}, {"top", {kFile, "old"}}};
        const Runtime to{{"d/f", {kFile, "new"}}, {"l", {kLink, "b"}}, {"top", {kFile, "new"}}};
        const QVector<Entry> entries{entry("d/f", kFile, "old"), entry("l", kLink, "a"), entry("top", kFile, "old")};
        QCOMPARE(rows(run(from, to, entries).moves), QStringList({"d/f:10", "l:10", "top:10"}));
        // Only below the root of the prefix can a directory hide an opaque marker.
        const Result held = run(from, to, entries, {}, false);
        QCOMPARE(rows(held.moves), QStringList({"l:10", "top:10"}));
        QCOMPARE(rows(held.blocking), QStringList({"d/f:10"}));
        QCOMPARE(held.held, 1);
        QVERIFY(!held.blocking.first().move);
    }
    void plan_entry_hides_dir_blocks() {
        const Runtime from{{"f", {kFile, "x"}}}, to{{"f", {kDir, {}}}, {"l", {kDir, {}}}};
        const Result result = run(from, to, {entry("f", kFile, "x"), entry("l", kLink, "t")});
        QCOMPARE(rows(result.blocking), QStringList({"f:11", "l:11"}));
    }
    void plan_changed_system_file_blocks() {
        const Runtime from{{"content", {kFile, "old"}}, {"dropped", {kFile, "old"}}, {"mode", {kFile, "old"}}, {"type", {kFile, "old"}}};
        const Runtime to{{"added", {kFile, "n"}}, {"content", {kFile, "new"}}, {"mode", {kFile, "new"}}, {"type", {kFile, "new"}}};
        const Result result = run(from, to, {entry("added", kFile, "u"), entry("content", kFile, "u"), entry("dropped", kFile, "u"),
                                             entry("mode", S_IFREG | 0755, "old"), entry("type", kLink, "old")});
        QCOMPARE(rows(result.blocking), QStringList({"added:12", "content:12", "dropped:12", "mode:12", "type:12"}));
        QCOMPARE(rows(result.moves), QStringList());
    }
    void plan_unknown_kept() {
        const Runtime from{{"dropped", {kFile, "old"}}};
        const Result result = run(from, {}, {entry("dropped", kFile, "old"), entry("mine", kFile), entry("sock", S_IFSOCK)});
        QCOMPARE(rows(result.kept), QStringList({"dropped:13", "mine:13", "sock:13"}));
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    // Each entry meets the condition of a later row too.
    void firstMatchingRuleWins() {
        const Runtime from{{"imp", {kFile, "old"}}, {"o/s", {kFile, "old"}}, {"same", {kFile, "x"}}, {"var", {kFile, "old"}}};
        const Runtime to{{"imp", {kFile, "old"}}, {"o/s", {kFile, "new"}}, {"same", {kFile, "x"}}, {"var", {kDir, {}}},
                         {"o/w", {kFile, "n"}}, {"private/etc/passwd", {kDir, {}}}};
        Entry o = entry("o", kDir);
        o.overlay.insert("opaque", "y");
        const Result result = run(from, to, {entry("imp", kFile, "old"), o, entry("o/s", kFile, "old"), entry("o/w", kWhiteout),
                                             entry("private/etc/passwd", kFile, "w"), entry("same", kFile, "x"), entry("var", kFile, "old")},
                                  {{}, {"imp", "var"}});
        QCOMPARE(rows(result.kept), QStringList({"imp:2", "o/s:4", "o/w:4", "private/etc/passwd:5", "same:3"}));
        QCOMPARE(result.counts[int(Rule::VarTmp)], 1);
        QCOMPARE(rows(result.moves) + rows(result.blocking), QStringList());
    }
    void listsAreLimitedButCounted() {
        const Result result = run({}, {}, {entry("a", kFile), entry("b", kFile), entry("c", kFile)}, {}, true, 2);
        QCOMPARE(result.kept.size(), 2);
        QCOMPARE(result.keptOmitted, 1);
        QCOMPARE(result.keptCount, 3);
    }
    void onlyWhatCanBeComparedIsHashed() {
        const Runtime from{{"f", {kFile, "x"}}}, to{{"g", {kFile, "y"}}};
        QVERIFY(needsHash(entry("f", kFile), from, to));
        QVERIFY(needsHash(entry("g", kFile), from, to));
        QVERIFY(!needsHash(entry("h", kFile), from, to));
        QVERIFY(!needsHash(entry("f", S_IFREG | 0755), from, to));
        // Two files that were not hashed are not the same.
        QCOMPARE(rows(run({{"f", {kFile, {}}}}, {{"f", {kFile, {}}}}, {entry("f", kFile)}).blocking), QStringList({"f:12"}));
    }
};
QTEST_GUILESS_MAIN(PrefixPlanTest)
#include "prefixplan_test.moc"
