// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneedsapply.h"
#include "core.h"
#include "depscli.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

namespace {
const QString kHydra = "/System/Library/PrivateFrameworks/Hydra.framework/Versions/C/Hydra";
const QString kHydraData = "/System/Library/PrivateFrameworks/Hydra.framework/Versions/C/Resources/h.strings";
const QString kEmojiData = "/System/Library/PrivateFrameworks/CoreEmoji.framework/Resources/e.plist";
const QString kLangidData = "/usr/share/langid/langid.inv";
const QString kLangid = "Assertion failed: (stat(path, &stat_data) == 0), function _open_and_mmap_for_reading, file LanguageIdentifier.c, line 630.\n";
const QString kEmoji = "CoreEmoji framework bundle could not be found\n";
const QByteArray kMachO("\xcf\xfa\xed\xfe library", 12);
QString notFound(const QString &name) { return "Library not loaded: " + name + "\n  Referenced from: /a\n  Reason: image not found\n"; }
const QString kLog = notFound(kHydra) + kEmoji + kLangid;
const QStringList kAll{"library:" + kHydra, "framework-resources:CoreEmoji", "data:langid"};

void put(const QString &path, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}
QByteArray read(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<none>");
}

struct Setup {
    QTemporaryDir dir;
    const QString volume = dir.path() + "/volume", prefix = dir.path() + "/prefix", tree = dir.path() + "/runtime",
                  log = dir.path() + "/run.log", store = dir.path() + "/needs";
    const QString binary = prefix + "/Applications/T.app/Contents/MacOS/T";
    AppNeeds::ApplyRequest request;
    AppNeeds::ApplyReport report;
    QString code, error;
    Setup() {
        QDir().mkpath(volume + "/Applications"); QDir().mkpath(volume + "/System/Library"); QDir().mkpath(tree + "/System/Library");
        put(binary);
        put(prefix + "/Applications/T.app/Contents/Info.plist",
            "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>T</string></dict></plist>");
        put(volume + kHydra, kMachO); put(volume + kHydraData, "hydra"); put(volume + kEmojiData, "emoji"); put(volume + kLangidData, "lang");
        request.need = {prefix, "Applications/T.app", tree, volume, log, {}};
        request.store = store;
    }
    // One run with this log text ("" for none), agreeing to `agree` with the executable last seen.
    bool run(const QString &text, const QStringList &agree = {}) {
        if (!text.isEmpty()) put(log, text.toUtf8());
        request.need.log = text.isEmpty() ? QString() : log;
        request.agree = agree;
        request.executable = agree.isEmpty() ? QString() : report.executable;
        code.clear(); error.clear();
        AppNeeds::ApplyReport next;
        const bool ok = AppNeeds::apply(request, &next, &code, &error);
        if (ok) report = next;
        return ok;
    }
    // Lists, then agrees.
    bool agreeTo(const QString &text, const QStringList &agree) { return run(text) && run(text, agree); }
    AppNeeds::Item item(const QString &name) const {
        for (const auto &i : report.report.items) if (i.name == name) return i;
        return {{}, {}, {}, "absent", {}, {}};
    }
    QString status(const QString &name) const { return item(name).status; }
    QStringList offered() const {
        QStringList tokens;
        for (const auto &offer : report.offers) tokens << offer.token;
        return tokens;
    }
    QByteArray copied(const QString &rel) const { return read(prefix + rel); }
    bool nothingCopied() const {
        return !QFileInfo::exists(prefix + "/System") && !QFileInfo::exists(prefix + "/usr");
    }
    QString record() const {
        const auto found = QDir(store).entryList({"*.json"});
        return found.size() == 1 ? store + '/' + found[0] : QString();
    }
};
}

class AppNeedsApplyTest : public QObject {
    Q_OBJECT
private slots:
    void nothingWithoutAgreement() {
        Setup s;
        QVERIFY2(s.run(kLog), qPrintable(s.error));
        QVERIFY(s.nothingCopied() && s.record().isEmpty() && !s.report.report.satisfied());
        QCOMPARE(s.offered(), kAll);
        QVERIFY(s.report.offers[0].bytes > qint64(kMachO.size()) && s.report.offers[2].bytes > 0);
        QCOMPARE(s.report.executable.size(), 64);
    }
    void importsExactlyWhatWasAgreed() {
        Setup s;
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QCOMPARE(s.copied(kLangidData), QByteArray("lang")); QCOMPARE(s.status("langid"), QString("present"));
        QCOMPARE(s.item("langid").detail, QString("imported"));
        QCOMPARE(s.copied(kHydra), QByteArray("<none>")); QCOMPARE(s.copied(kEmojiData), QByteArray("<none>"));
        QCOMPARE(s.offered(), kAll.mid(0, 2));
        QVERIFY2(s.run(kLog, kAll), qPrintable(s.error));
        QCOMPARE(s.copied(kHydra), kMachO); QCOMPARE(s.copied(kHydraData), QByteArray("hydra")); QCOMPARE(s.copied(kEmojiData), QByteArray("emoji"));
        QVERIFY(s.report.report.satisfied() && s.offered().isEmpty());
        QVERIFY(read(s.prefix + "/.darling-launcher/libraries.json").contains(kHydra.toUtf8()));
        // A new name asks again, and only that one.
        put(s.volume + "/usr/lib/libnew.dylib", kMachO);
        QVERIFY(s.run(kLog + notFound("/usr/lib/libnew.dylib")));
        QCOMPARE(s.offered(), QStringList{"library:/usr/lib/libnew.dylib"});
        QCOMPARE(s.copied("/usr/lib/libnew.dylib"), QByteArray("<none>"));
    }
    void changedExecutableAsksAgain() {
        Setup s;
        s.request.need.volume = s.dir.path() + "/gone";
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QCOMPARE(s.status("langid"), QString("volume_unavailable"));
        const QString seen = s.report.executable;
        put(s.binary, "another build");
        s.request.need.volume = s.volume;
        s.request.agree = {"data:langid"}; s.request.executable = seen;
        AppNeeds::ApplyReport out;
        QVERIFY(!AppNeeds::apply(s.request, &out, &s.code, &s.error));
        QCOMPARE(s.code, QString("executable-changed"));
        QVERIFY(s.run(kLog));
        QVERIFY(s.report.forgotten && s.report.executable != seen && s.nothingCopied());
        QCOMPARE(s.offered(), kAll);
        QVERIFY(!s.run(QString())); QCOMPARE(s.code, QString("no-needs"));
    }
    void onlyWhatTheReportAsksFor() {
        Setup s;
        put(s.volume + "/System/Library/Frameworks/Real.framework/Resources/r");
        put(s.tree + "/System/Library/Frameworks/Real.framework/own");
        const QString real = "/System/Library/Frameworks/Real.framework/Versions/A/Real";
        put(s.volume + real, kMachO);
        for (const QString &token : {QString("framework-resources:Real"), QString("library:" + real), QString("data:../x"), QString("nonsense")}) {
            QVERIFY(s.run(notFound(real) + kLangid));
            QVERIFY(!s.run(notFound(real) + kLangid, {"data:langid", token}));
            QCOMPARE(s.code, QString("not-asked"));
            QVERIFY(s.nothingCopied() && s.record().isEmpty());
        }
        QCOMPARE(s.status("langid"), QString("available"));
        QVERIFY(s.run(notFound(real)));
        QCOMPARE(s.status(real), QString("runtime")); QVERIFY(s.offered().isEmpty());
    }
    void shippedAndExistingFilesStay() {
        Setup s;
        put(s.tree + kEmojiData, "darling's own");
        put(s.volume + "/System/Library/PrivateFrameworks/CoreEmoji.framework/Resources/more", "more");
        put(s.prefix + kLangidData, "mine");
        QVERIFY(s.run(kEmoji + kLangid));
        QCOMPARE(s.status("langid"), QString("conflict"));
        QVERIFY2(s.run(kEmoji + kLangid, {"framework-resources:CoreEmoji", "data:langid"}), qPrintable(s.error));
        QCOMPARE(s.copied("/System/Library/PrivateFrameworks/CoreEmoji.framework/Resources/more"), QByteArray("more"));
        QCOMPARE(s.copied(kEmojiData), QByteArray("<none>"));
        QCOMPARE(s.copied(kLangidData), QByteArray("mine"));
    }
    void linksDoNotLeaveTheAllowedFolders() {
        Setup s;
        // Beside the volume, with a tail that reads like a library folder of it.
        const QString outside = s.dir.path() + "/walume/usr/lib/libout.dylib", home = s.volume + "/Users/u/private";
        put(outside, kMachO); put(home, kMachO);
        QDir().mkpath(s.volume + "/usr/lib");
        QVERIFY(QFile::link(outside, s.volume + "/usr/lib/libout.dylib"));
        QVERIFY(QFile::link("../../Users/u/private", s.volume + "/usr/lib/libhome.dylib"));
        put(s.volume + "/usr/lib/libreal.1.dylib", kMachO);
        QVERIFY(QFile::link("libreal.1.dylib", s.volume + "/usr/lib/libreal.dylib"));
        const QString text = notFound("/usr/lib/libout.dylib") + notFound("/usr/lib/libhome.dylib") + notFound("/usr/lib/libreal.dylib");
        QVERIFY(s.run(text));
        QCOMPARE(s.offered(), QStringList{"library:/usr/lib/libreal.dylib"});
        QVERIFY(s.run(text, s.offered()));
        QCOMPARE(s.copied("/usr/lib/libreal.dylib"), kMachO);
        QCOMPARE(s.copied("/usr/lib/libout.dylib"), QByteArray("<none>")); QCOMPARE(s.copied("/usr/lib/libhome.dylib"), QByteArray("<none>"));
    }
    void missingVolumeIsNamedAndTheItemStaysPending() {
        Setup s;
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QVERIFY(QFile::rename(s.volume, s.volume + ".away"));
        s.request.need.volume.clear();
        QDir(s.prefix + "/usr").removeRecursively();
        QVERIFY2(s.run(QString()), qPrintable(s.error));
        QCOMPARE(s.status("langid"), QString("volume_unavailable"));
        QVERIFY2(s.item("langid").detail.contains(s.volume), qPrintable(s.item("langid").detail));
        QVERIFY(!s.report.report.satisfied());
        QVERIFY(QFile::rename(s.volume + ".away", s.volume));
        QVERIFY(s.run(QString())); // no log, no --agree, the stored volume
        QCOMPARE(s.copied(kLangidData), QByteArray("lang"));
    }
    void runningPrefixIsRefused() {
        Setup s;
        QVERIFY(s.run(kLog));
        const auto probe = PrefixState::systemProcFs().socketMayBeLive;
        const auto restore = qScopeGuard([&] { PrefixState::systemProcFs().socketMayBeLive = probe; });
        PrefixState::systemProcFs().socketMayBeLive = [](const QString &) { return true; };
        QVERIFY(!s.run(kLog, {"data:langid"}));
        QCOMPARE(s.code, QString("prefix-running"));
        QVERIFY(s.nothingCopied());
        PrefixState::systemProcFs().socketMayBeLive = probe;
        QVERIFY(s.run(QString())); // what was agreed is pending
        QCOMPARE(s.copied(kLangidData), QByteArray("lang"));
    }
    void limitsPerApp() {
        Setup s;
        QString text;
        QStringList tokens;
        for (int i = 0; i <= AppNeeds::kMaxImportFrameworks; ++i) {
            const QString name = QString("F%1").arg(i);
            put(s.volume + "/System/Library/Frameworks/" + name + ".framework/Resources/r");
            text += name + " framework bundle could not be found\n";
            tokens << "framework-resources:" + name;
        }
        QVERIFY(s.agreeTo(text, tokens));
        QCOMPARE(s.status("F15"), QString("present")); QCOMPARE(s.status("F16"), QString("over_limit"));
        QVERIFY(!QFileInfo::exists(s.prefix + "/System/Library/Frameworks/F16.framework"));
        s.request.overLimit = true;
        QVERIFY(s.run(QString()));
        QCOMPARE(s.status("F16"), QString("present"));
    }
    void sizeLimit() {
        Setup s;
        QFile big(s.volume + "/System/Library/PrivateFrameworks/CoreEmoji.framework/Resources/big");
        QVERIFY(big.open(QIODevice::WriteOnly) && big.resize(AppNeeds::kMaxImportBytes + 1)); // sparse: never copied
        big.close();
        QVERIFY(s.agreeTo(kEmoji, {"framework-resources:CoreEmoji"}));
        QCOMPARE(s.status("CoreEmoji"), QString("over_limit"));
        QVERIFY(s.nothingCopied());
    }
    void fullDiskLeavesNothingHalf() {
        Setup s;
        s.request.freeBytes = [](const QString &) { return qint64(100); };
        QVERIFY(s.agreeTo(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QVERIFY(s.nothingCopied() && !QFileInfo::exists(s.prefix + "/.darling-launcher/libraries.json"));
        s.request.freeBytes = {};
        QVERIFY(s.run(QString()));
        QCOMPARE(s.copied(kHydra), kMachO);
    }
    void interruptedLibraryImportIsFinished() {
        Setup s;
        s.request.options.abortAfter = [](const QString &stage) { return stage == "upper"; };
        QVERIFY(s.agreeTo(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QVERIFY(!QFileInfo::exists(s.prefix + "/.darling-launcher/libraries.json"));
        s.request.options.abortAfter = {};
        QVERIFY(s.run(QString()));
        QCOMPARE(s.status(kHydra), QString("present"));
        QVERIFY(read(s.prefix + "/.darling-launcher/libraries.json").contains(kHydra.toUtf8()));
    }
    void failureHalfWayStaysPending() {
        Setup s;
        const QString share = s.prefix + "/usr/share/langid";
        QVERIFY(QDir().mkpath(share) && QFile::setPermissions(share, QFile::ReadOwner | QFile::ExeOwner));
        const auto restore = qScopeGuard([&] { QFile::setPermissions(share, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); });
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QCOMPARE(s.status("langid"), QString("failed"));
        QVERIFY(QDir(share).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
        QVERIFY(read(s.record()).contains("data:langid"));
    }
    void refusedLibraries() {
        Setup s;
        put(s.volume + kHydra, "#!/bin/sh\n");
        QVERIFY(s.agreeTo(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QCOMPARE(s.copied(kHydra), QByteArray("<none>"));
        put(s.volume + kHydra, kMachO);
        put(s.prefix + "/.darling-launcher/libraries.json", "{\"version\":1,\"enabled\":false,\"libraries\":[]}");
        QDir(s.prefix + "/System").removeRecursively();
        QVERIFY(s.run(QString()));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QVERIFY(s.nothingCopied()); // not even the resources that would come with it
        put(s.prefix + "/.darling-launcher/libraries.json",
            "{\"version\":1,\"enabled\":true,\"libraries\":[{\"installName\":\"" + kHydra.toUtf8() + "\",\"id\":\"" + Libraries::idFor(kHydra).toUtf8()
                + "\",\"enabled\":false,\"source\":{\"kind\":\"volume\",\"cacheUUID\":\"\",\"toolVersion\":\"\",\"sha256\":\"" + QByteArray(64, '0') + "\"}}]}");
        QVERIFY(s.run(QString()));
        QVERIFY2(s.item(kHydra).detail.contains("switched off"), qPrintable(s.item(kHydra).detail));
        QVERIFY(s.nothingCopied());
    }
    void damagedAgreementsAreNotTrusted() {
        Setup s;
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QByteArray stored = read(s.record());
        QDir(s.prefix + "/usr").removeRecursively();
        put(s.record(), stored.replace("data:langid", "framework-resources:../../x"));
        QVERIFY(!s.run(kLog)); QCOMPARE(s.code, QString("bad-store"));
        put(s.record(), "{");
        QVERIFY(!s.run(kLog)); QCOMPARE(s.code, QString("bad-store"));
        QVERIFY(!QFileInfo::exists(s.prefix + "/usr"));
    }
    void madeUpNamesDoNotPushOutRealOnes() {
        Setup s;
        QString text;
        for (int i = 0; i < 2 * AppNeeds::kMaxItems; ++i) text += notFound(QString("/usr/lib/libmadeup%1.dylib").arg(i));
        QVERIFY(s.run(text + kLangid));
        QVERIFY(s.report.report.itemsTruncated);
        QCOMPARE(s.report.report.items.size(), AppNeeds::kMaxItems);
        QCOMPARE(s.offered(), QStringList{"data:langid"});
    }
    void plantedTextNeverReachesTheTerminal() {
        Setup s;
        put(s.log, kLog.toUtf8());
        const QByteArray data = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", QFile::encodeName(s.dir.path() + "/data"));
        const auto restore = qScopeGuard([&] { data.isNull() ? qunsetenv("XDG_DATA_HOME") : qputenv("XDG_DATA_HOME", data); });
        QString out, err;
        const auto run = [&](const QStringList &args) {
            out.clear(); err.clear();
            QTextStream o(&out), e(&err);
            return depsMain(args, o, e);
        };
        const QStringList base{"import", "--prefix", s.prefix, "--app", "Applications/T.app", "--runtime-root", s.tree, "--log", s.log};
        const QStringList volume{"--volume", s.volume};
        QVERIFY(s.run(kLog));
        // The guest writes libraries.json; its loader quotes the bad name in the error.
        put(s.prefix + "/.darling-launcher/libraries.json",
            "{\"version\":1,\"enabled\":true,\"libraries\":[{\"installName\":\"/usr/lib/x\\n\\u001b[2JTo agree\",\"id\":\"0\",\"enabled\":true,"
            "\"source\":{\"kind\":\"volume\",\"cacheUUID\":\"\",\"toolVersion\":\"\",\"sha256\":\"\"}}]}");
        QCOMPARE(run(base + volume + QStringList{"--executable", s.report.executable, "--agree", "library:" + kHydra}), 1);
        QVERIFY2(out.contains("??[2JTo agree") && !out.contains(QChar(0x1b)) && !out.contains("\n[2J"), qPrintable(out));
        QVERIFY(s.run(kLog, {"library:" + kHydra}));
        QVERIFY(!s.item(kHydra).detail.contains(QChar(0x1b)) && !s.item(kHydra).detail.contains('\n'));
        QCOMPARE(run(base + volume + QStringList{"--executable", s.report.executable, "--agree", "data:\x1b[2J", "--json"}), 1);
        QVERIFY2(!err.contains(QChar(0x1b)) && !out.contains("\\u001b"), qPrintable(err + out));
        QCOMPARE(run(base + QStringList{"--volume", s.dir.path() + "/v\x1b[2J"}), 3);
        QVERIFY2(!out.contains(QChar(0x1b)) && out.contains("v?[2J (unavailable)") && out.contains("command is not printed"), qPrintable(out));
    }
    void storedVolumeBeatsAMountedOne() {
        Setup s;
        s.request.need.volume.clear();
        s.request.mountedVolume = s.volume;
        QVERIFY(s.agreeTo(kLog, {"data:langid"})); // nothing stored yet: the mounted one
        QCOMPARE(s.copied(kLangidData), QByteArray("lang"));
        const QString other = s.dir.path() + "/other";
        QDir().mkpath(other + "/Applications"); put(other + kHydra, kMachO); put(other + "/System/Library/x");
        QVERIFY(QFile::rename(s.volume, s.volume + ".away"));
        s.request.mountedVolume = other;
        QVERIFY(s.run(kLog, {"library:" + kHydra}));
        QCOMPARE(s.report.volume, s.volume);
        QCOMPARE(s.status(kHydra), QString("volume_unavailable"));
        QVERIFY(s.item(kHydra).detail.contains(s.volume));
        QCOMPARE(s.copied(kHydra), QByteArray("<none>"));
    }
    void listingCopiesAndStoresNothing() {
        Setup s;
        s.request.listOnly = true;
        QVERIFY(s.run(kLog));
        QVERIFY(!QFileInfo::exists(s.store) && s.report.agreed.isEmpty());
        QCOMPARE(s.offered(), kAll);
        s.request.listOnly = false;
        const QString away = s.volume + ".away";
        QVERIFY(QFile::rename(s.volume, away));
        QVERIFY(s.run(kLog, {"data:langid"}));
        QVERIFY(QFile::rename(away, s.volume));
        const QByteArray stored = read(s.record());
        s.request.listOnly = true;
        // A listing holds no lock, so it must not write: with the store read-only a write would fail the run.
        QVERIFY(QFile::setPermissions(s.store, QFile::ReadOwner | QFile::ExeOwner));
        const auto writable = qScopeGuard([&] { QFile::setPermissions(s.store, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner); });
        QVERIFY2(s.run(kLog), qPrintable(s.error)); // agreed and available now, and still only listed
        QVERIFY(s.nothingCopied());
        QCOMPARE(s.report.agreed, QStringList{"data:langid"});
        QCOMPARE(s.offered(), kAll.mid(0, 2));
        QCOMPARE(read(s.record()), stored);
    }
    void onlyAgreeingStoresTheVolume() {
        Setup s;
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        const QByteArray stored = read(s.record());
        s.request.need.volume = s.volume + ".mistyped";
        QVERIFY(s.run(kLog));
        QCOMPARE(s.report.volume, s.volume + ".mistyped");
        QCOMPARE(read(s.record()), stored);
    }
    void printedCommandNamesTheListedVolume() {
        Setup s;
        put(s.log, kLog.toUtf8());
        const QByteArray data = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", QFile::encodeName(s.dir.path() + "/data"));
        const auto restore = qScopeGuard([&] { data.isNull() ? qunsetenv("XDG_DATA_HOME") : qputenv("XDG_DATA_HOME", data); });
        QString out, err;
        QStringList mounted{s.volume};
        const auto run = [&](const QStringList &args) {
            out.clear(); err.clear();
            QTextStream o(&out), e(&err);
            return depsRun(args, o, e, [&] { return mounted; });
        };
        const QStringList base{"import", "--prefix", s.prefix, "--app", "Applications/T.app", "--runtime-root", s.tree, "--log", s.log};
        QCOMPARE(run(base + QStringList{"--list", "--agree", "data:langid", "--executable", "0"}), 2);
        QCOMPARE(run(base + QStringList{"--list"}), 3);
        QVERIFY2(!out.contains("--list") && !QFileInfo::exists(s.dir.path() + "/data"), qPrintable(out));
        QCOMPARE(run(base), 3); // the one mounted volume is picked, and written out
        QVERIFY2(out.contains("macOS volume: " + s.volume + "\n") && out.contains("--volume '" + s.volume + "' --executable"), qPrintable(out));
        QCOMPARE(run({"check", "--prefix", s.prefix, "--app", "Applications/T.app", "--runtime-root", s.tree, "--log", s.log}), 3);
        QVERIFY2(out.contains("macOS volume: " + s.volume + "\n") && out.contains("available\tlibrary"), qPrintable(out));
        mounted << s.volume + ".other"; // two mounted: neither is picked
        QCOMPARE(run(base), 3);
        QVERIFY2(out.contains("macOS volume: none (unavailable)") && !out.contains("--volume"), qPrintable(out));
        mounted = {s.volume};
        const QString odd = s.dir.path() + QString::fromUtf8("/v \xf0\x9f\x98\x80");
        QCOMPARE(run(base + QStringList{"--volume", odd}), 3);
        QVERIFY2(out.contains("--volume '" + odd + "' --executable") && out.count("--volume") == 1, qPrintable(out));
    }
    void unavailableVolumeIsStoredAsAnAbsolutePath() {
        Setup s;
        const QString here = QDir::currentPath();
        const auto restore = qScopeGuard([&] { QDir::setCurrent(here); });
        QVERIFY(QDir::setCurrent(s.dir.path()));
        s.request.need.volume = "gone";
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QVERIFY(read(s.record()).contains((s.dir.path() + "/gone").toUtf8()));
    }
    void whatIsShownIsWhatIsChecked() {
        Setup s;
        put(s.volume + kHydra, kMachO + QByteArray(100000, 'm'));
        QVERIFY(s.run(kLog));
        const qint64 total = s.report.offers[0].bytes;
        QVERIFY(total >= 2 * 100000 + 4096); // both copies of the library and its resources
        QCOMPARE(s.report.offers[0].resources, QString("Hydra"));
        s.request.freeBytes = [total](const QString &) { return total + FrameworkResources::Plan::kReserveBytes - 1; };
        QVERIFY(s.run(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QVERIFY(s.nothingCopied());
        s.request.freeBytes = [total](const QString &) { return total + FrameworkResources::Plan::kReserveBytes; };
        QVERIFY(s.run(QString()));
        QCOMPARE(s.status(kHydra), QString("present"));
    }
    void libraryIsRefusedBeforeAnythingIsCopied() {
        Setup s;
        const QString versions = s.volume + "/System/Library/PrivateFrameworks/Hydra.framework/Versions";
        QVERIFY(QFile::link("C", versions + "/Current"));
        const QString linked = QString(kHydra).replace("/C/", "/Current/");
        QVERIFY(s.run(notFound(linked)));
        QCOMPARE(s.status(linked), QString("unmapped"));
        QVERIFY(s.offered().isEmpty());
        s.request.options.maxImageBytes = 4;
        QVERIFY(s.agreeTo(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("failed"));
        QVERIFY(s.nothingCopied());
    }
    void runtimeFilesAreNotCounted() {
        Setup s;
        const QString big = "/System/Library/PrivateFrameworks/CoreEmoji.framework/Resources/big";
        put(s.volume + big, QByteArray(1 << 20, 'b')); put(s.tree + big);
        QVERIFY(s.run(kEmoji));
        QVERIFY2(s.report.offers[0].bytes < (1 << 20), qPrintable(QString::number(s.report.offers[0].bytes)));
    }
    void totalIsKeptAcrossRunsAndBuilds() {
        Setup s;
        const auto total = [&] { return QJsonDocument::fromJson(read(s.record())).object().value("bytes").toInteger(); };
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        const qint64 first = total();
        QVERIFY(first > 0);
        QVERIFY(s.run(kLog, {"framework-resources:CoreEmoji"}));
        const qint64 second = total();
        QVERIFY(second > first);
        put(s.binary, "another build");
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QCOMPARE(total(), second);
        QByteArray stored = read(s.record());
        put(s.record(), stored.replace("\"bytes\": " + QByteArray::number(second), "\"bytes\": " + QByteArray::number(AppNeeds::kMaxImportBytes)));
        QVERIFY(s.run(kLog, {"library:" + kHydra}));
        QCOMPARE(s.status(kHydra), QString("over_limit"));
    }
    void agreementFileIsPrivateLockedAndVersioned() {
        Setup s;
        QVERIFY(s.agreeTo(kLog, {"data:langid"}));
        QVERIFY(!(QFile::permissions(s.record()) & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)));
        {
            const QStringList locks = QDir(s.store).entryList({"*.lock"});
            QCOMPARE(locks.size(), 1);
            QString why;
            SafeFs::Fd held(SafeFs::lockFile(s.store, locks[0], 0700, &why));
            QVERIFY(held.fd >= 0);
            QVERIFY(!s.run(kLog));
            QCOMPARE(s.code, QString("bad-store"));
        }
        QByteArray stored = read(s.record());
        QVERIFY(stored.contains("\"version\": 1"));
        put(s.record(), stored.replace("\"version\": 1", "\"version\": 2"));
        QVERIFY(!s.run(kLog));
        QCOMPARE(s.code, QString("bad-store"));
    }
    void commandLine() {
        Setup s;
        put(s.log, kLog.toUtf8());
        const QByteArray data = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", QFile::encodeName(s.dir.path() + "/data"));
        const auto restore = qScopeGuard([&] { data.isNull() ? qunsetenv("XDG_DATA_HOME") : qputenv("XDG_DATA_HOME", data); });
        QString out, err;
        const auto run = [&](const QStringList &args) {
            out.clear(); err.clear();
            QTextStream o(&out), e(&err);
            return depsMain(args, o, e);
        };
        const QStringList base{"import", "--prefix", s.prefix, "--app", "Applications/T.app", "--runtime-root", s.tree, "--volume", s.volume, "--log", s.log};
        QCOMPARE(run(base), 3);
        QVERIFY2(out.contains("Not imported without your agreement") && out.contains("--agree 'data:langid'") && out.contains("--prefix '" + s.prefix + "'"), qPrintable(out));
        QVERIFY(out.contains("with the resources of Hydra.framework"));
        QCOMPARE(run(base + QStringList{"--json"}), 3);
        const auto root = QJsonDocument::fromJson(out.toUtf8()).object();
        const QString sha = root.value("executable_sha256").toString();
        QCOMPARE(root.value("needs_agreement").toArray().size(), 3);
        QCOMPARE(run(base + QStringList{"--agree", "data:langid"}), 2);
        QCOMPARE(run(base + QStringList{"--executable", sha}), 2);
        QCOMPARE(run(base + QStringList{"--executable", "0", "--agree", "data:langid", "--json"}), 1);
        QVERIFY(out.contains("executable-changed") && s.nothingCopied());
        QStringList all = base + QStringList{"--executable", sha};
        for (const QString &token : kAll) all << "--agree" << token;
        QCOMPARE(run(all), 0);
        QVERIFY(QDir(s.dir.path() + "/data/darling-launcher/needs").entryList({"*.json"}).size() == 1);
        QCOMPARE(run({"--help"}), 0); QVERIFY(out.contains("deps import"));
    }
};
QTEST_GUILESS_MAIN(AppNeedsApplyTest)
#include "appneedsapply_test.moc"
