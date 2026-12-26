// SPDX-License-Identifier: GPL-3.0-or-later
// All images here are synthetic bytes built by this file; no Apple files are read.
#include "macho.h"
#include "macho_fixture.h"
#include <QMap>
#include <QtTest>

using MachO::kSubtypeArm64;
using MachO::kSubtypeArm64e;

struct FatSlice { quint32 cpu, sub; QByteArray bytes; int offset = -1; int sizeOverride = -1; };
static QByteArray fat(QList<FatSlice> slices) {
    QByteArray b; put32(b, 0xcafebabe, true); put32(b, slices.size(), true);
    int next = 8 + 20 * slices.size(), table = b.size();
    b.resize(next);
    for (auto &s : slices) {
        if (s.offset < 0) s.offset = next;
        next = s.offset + s.bytes.size();
        if (b.size() < next) b.resize(next);
        b.replace(s.offset, s.bytes.size(), s.bytes);
    }
    QByteArray t;
    for (const auto &s : slices) {
        put32(t, s.cpu, true); put32(t, s.sub, true); put32(t, s.offset, true);
        put32(t, s.sizeOverride >= 0 ? s.sizeOverride : s.bytes.size(), true); put32(t, 3, true);
    }
    b.replace(table, t.size(), t);
    return b;
}
static QStringList names(const MachO::Dependencies &d) {
    QStringList n; for (const auto &x : d.dependencies) n << x.installName; return n;
}
static bool read(const QByteArray &img, quint32 pref, bool fallback, MachO::Dependencies *d, QString *err = nullptr) {
    QString local; return MachO::readDependencies(img, pref, fallback, d, err ? err : &local);
}
static const quint32 kArm64 = 0x0100000c;
static const QString kA = "/usr/lib/libA.dylib", kB = "/usr/lib/libB.dylib", kC = "/usr/lib/libC.dylib";

class MachOTest : public QObject {
    Q_OBJECT
private slots:
    void thinArm64e() {
        MachO::Dependencies d;
        QVERIFY(read(thin(2, {kA, kB}), kSubtypeArm64e, false, &d));
        QCOMPARE(names(d), QStringList({kA, kB}));
        QCOMPARE(d.subtype, 2u); QVERIFY(!d.usedFallback);
    }
    void allDylibCommandKindsAndNoOthers() {
        QList<QByteArray> cmds = {dylibCmd(kA, 0xc), dylibCmd(kB, 0x80000018), dylibCmd("/usr/lib/r.dylib", 0x8000001f),
                                  dylibCmd("/usr/lib/l.dylib", 0x20), dylibCmd("/usr/lib/u.dylib", 0x80000023),
                                  dylibCmd("/usr/lib/id.dylib", 0xd)}; // LC_ID_DYLIB is not a dependency
        MachO::Dependencies d;
        QVERIFY(read(thinWith(2, cmds), kSubtypeArm64e, false, &d));
        QCOMPARE(d.dependencies.size(), 5);
        QVERIFY(d.dependencies[1].weak); QVERIFY(!d.dependencies[0].weak);
        QVERIFY(!names(d).contains("/usr/lib/id.dylib"));
    }
    void maskedSubtype() {
        MachO::Dependencies d;
        QVERIFY(read(thin(0x81000002, {kA}), kSubtypeArm64e, false, &d));
        QCOMPARE(d.subtype, 2u);
    }
    void fatPicksPreferredSlice() {
        const QByteArray img = fat({{kArm64, 0, thin(0, {kA})}, {kArm64, 2, thin(2, {kB})}});
        MachO::Dependencies d;
        QVERIFY(read(img, kSubtypeArm64e, false, &d)); QCOMPARE(names(d), QStringList({kB})); QVERIFY(!d.usedFallback);
        QVERIFY(read(img, kSubtypeArm64, false, &d)); QCOMPARE(names(d), QStringList({kA}));
    }
    void fallbackOnlyWhenAsked() {
        const QByteArray img = fat({{kArm64, 0, thin(0, {kA})}});
        MachO::Dependencies d; QString err;
        QVERIFY(!read(img, kSubtypeArm64e, false, &d, &err));
        QVERIFY(read(img, kSubtypeArm64e, true, &d)); QVERIFY(d.usedFallback); QCOMPARE(d.subtype, 0u);
        QVERIFY(!read(thin(0, {kA}), kSubtypeArm64e, false, &d));
        QVERIFY(read(thin(0, {kA}), kSubtypeArm64e, true, &d)); QVERIFY(d.usedFallback);
    }
    void rejectsOtherCpuAndMagic() {
        MachO::Dependencies d;
        QVERIFY(!read(thinWith(2, {dylibCmd(kA)}, 0x01000007), kSubtypeArm64e, true, &d));
        QByteArray bad = thin(2, {kA}); bad[0] = 0;
        QVERIFY(!read(bad, kSubtypeArm64e, true, &d));
        QVERIFY(!read(QByteArray(), kSubtypeArm64e, true, &d));
    }
    void truncated() {
        const QByteArray img = thin(2, {kA, kB});
        MachO::Dependencies d;
        for (int len : {3, 20, 31, 40, int(img.size()) - 1}) QVERIFY2(!read(img.left(len), kSubtypeArm64e, false, &d), qPrintable(QString::number(len)));
    }
    void limitsReject_data() {
        QTest::addColumn<QByteArray>("image");
        QList<QByteArray> many(5000, QByteArray());
        for (auto &c : many) { put32(c, 0x32); put32(c, 8); }
        QTest::newRow("ncmds over cap") << thinWith(2, many);
        QByteArray huge; put32(huge, 0x32); put32(huge, 2 << 20); huge.append(QByteArray((2 << 20) - 8, '\0'));
        QTest::newRow("sizeofcmds over cap") << thinWith(2, {huge});
        QByteArray odd = dylibCmd(kA); patch32(odd, 4, quint32(odd.size()) - 4);
        QTest::newRow("cmdsize not multiple of 8") << thinWith(2, {odd});
        QByteArray tiny; put32(tiny, 0x32); put32(tiny, 0);
        QTest::newRow("cmdsize below header") << thinWith(2, {tiny});
        QByteArray past = dylibCmd(kA); patch32(past, 4, quint32(past.size()) + 64);
        QTest::newRow("cmd past sizeofcmds") << (thinWith(2, {past}) + QByteArray(256, '\0'));
        QByteArray offFile = thin(2, {kA}); patch32(offFile, 20, 4096);
        QTest::newRow("sizeofcmds past file") << offFile;
        QByteArray nameAtEnd = dylibCmd(kA); patch32(nameAtEnd, 8, quint32(nameAtEnd.size()));
        QTest::newRow("name offset past cmd") << thinWith(2, {nameAtEnd});
        QByteArray nameInHdr = dylibCmd(kA); patch32(nameInHdr, 8, 8);
        QTest::newRow("name offset inside header") << thinWith(2, {nameInHdr});
        QByteArray noNul; put32(noNul, 0xc); put32(noNul, 32); put32(noNul, 24); put32(noNul, 0); put32(noNul, 0); put32(noNul, 0);
        noNul.append("/usr/lib");
        QTest::newRow("name without NUL") << thinWith(2, {noNul});
        QTest::newRow("name too long") << thinWith(2, {dylibCmd("/" + QString(2000, 'a'))});
        QByteArray t = thin(2, {kA});
        QTest::newRow("fat count zero") << fat({});
        QList<FatSlice> manySlices; for (int i = 0; i < 17; ++i) manySlices.append({kArm64, quint32(i), thin(i, {kA})});
        QTest::newRow("fat count over cap") << fat(manySlices);
        QTest::newRow("fat slice past file") << fat({{kArm64, 2, t, -1, int(t.size()) + 100}});
        QTest::newRow("fat slices overlap") << fat({{kArm64, 0, t, 100}, {kArm64, 2, t, 100 + int(t.size()) - 10}});
        QTest::newRow("fat duplicate slices") << fat({{kArm64, 2, t}, {kArm64, 2, t}});
        QTest::newRow("fat 64 magic") << [] { QByteArray b = fat({{kArm64, 2, thin(2, {kA})}}); patch32(b, 0, 0xcafebabf, true); return b; }();
        QTest::newRow("fat ambiguous fallback") << fat({{kArm64, 1, thin(1, {kA})}, {kArm64, 3, thin(3, {kA})}});
        QTest::newRow("fat arch/subtype disagree") << fat({{kArm64, 0, t}});
    }
    void limitsReject() {
        QFETCH(QByteArray, image); MachO::Dependencies d; QString err;
        QVERIFY(!MachO::readDependencies(image, kSubtypeArm64e, true, &d, &err));
        QVERIFY(!err.isEmpty());
    }
    void closureOrderRelativeAndUnresolved() {
        QMap<QString, QByteArray> fs = {{kA, thin(2, {kB, "/usr/lib/missing.dylib"})}, {kB, thin(2, {})}};
        int rpathCalls = 0;
        auto resolver = [&](const QString &n) -> std::optional<QByteArray> {
            if (n.startsWith('@')) ++rpathCalls;
            return fs.contains(n) ? std::optional(fs[n]) : std::nullopt;
        };
        MachO::Closure c; QString err;
        QVERIFY2(MachO::dependencyClosure(thin(2, {kA, "@rpath/X.framework/X"}), resolver, 2, false, &c, &err), qPrintable(err));
        QCOMPARE(c.installNames, QStringList({kA, kB, "/usr/lib/missing.dylib"}));
        QCOMPARE(c.unresolved, QStringList({"/usr/lib/missing.dylib"}));
        QCOMPARE(c.unresolvableRelative, QStringList({"@rpath/X.framework/X"}));
        QCOMPARE(rpathCalls, 0);
    }
    void fat64IsNamedInError() {
        QByteArray b = fat({{kArm64, 2, thin(2, {kA})}}); patch32(b, 0, 0xcafebabf, true);
        MachO::Dependencies d; QString err;
        QVERIFY(!read(b, kSubtypeArm64e, true, &d, &err));
        QVERIFY(err.contains("FAT_MAGIC_64"));
    }
    void closureRelativeFloodIsCapped() {
        QStringList rel; for (int i = 0; i < 300; ++i) rel << QString("@rpath/L%1.dylib").arg(i);
        MachO::Closure c; QString err;
        QVERIFY(!MachO::dependencyClosure(thin(2, rel), [](const QString &) { return std::optional<QByteArray>(); }, 2, false, &c, &err));
        QVERIFY(err.contains("node cap"));
    }
    void closureTerminatesOnCycle() {
        QMap<QString, QByteArray> fs = {{kA, thin(2, {kB})}, {kB, thin(2, {kA})}};
        int calls = 0;
        auto resolver = [&](const QString &n) -> std::optional<QByteArray> { ++calls; return fs.value(n); };
        MachO::Closure c; QString err;
        QVERIFY2(MachO::dependencyClosure(thin(2, {kA}), resolver, 2, false, &c, &err), qPrintable(err));
        QCOMPARE(c.installNames, QStringList({kA, kB}));
        QCOMPARE(calls, 2);
    }
    void closureNodeCap() {
        QStringList names; for (int i = 0; i < 300; ++i) names << QString("/usr/lib/lib%1.dylib").arg(i);
        MachO::Closure c; QString err;
        QVERIFY(!MachO::dependencyClosure(thin(2, names), [](const QString &) { return std::optional<QByteArray>(); }, 2, false, &c, &err));
        QVERIFY(err.contains("node cap"));
    }
    void closureDepthCap() {
        auto chain = [](int length) {
            return [length](const QString &n) -> std::optional<QByteArray> {
                const int i = n.mid(12, n.size() - 18).toInt();
                return thin(2, i + 1 < length ? QStringList(QString("/usr/lib/lib%1.dylib").arg(i + 1)) : QStringList());
            };
        };
        MachO::Closure c; QString err;
        QVERIFY2(MachO::dependencyClosure(thin(2, {"/usr/lib/lib0.dylib"}), chain(20), 2, false, &c, &err), qPrintable(err));
        QCOMPARE(c.installNames.size(), 20);
        QVERIFY(!MachO::dependencyClosure(thin(2, {"/usr/lib/lib0.dylib"}), chain(60), 2, false, &c, &err));
        QVERIFY(err.contains("depth cap"));
    }
    void closureFailsOnMalformedDependency() {
        MachO::Closure c; QString err;
        QVERIFY(!MachO::dependencyClosure(thin(2, {kA}), [](const QString &) { return std::optional(QByteArray("junk")); }, 2, false, &c, &err));
        QVERIFY(err.contains(kA));
    }
    void arm64SubtypesReadsOnlyTheHeaders() {
        QList<quint32> subs; QString err;
        QVERIFY(MachO::arm64Subtypes(thin(2, {}).left(16), &subs, &err)); QCOMPARE(subs, QList<quint32>({2}));
        QVERIFY(MachO::arm64Subtypes(thinWith(0x80000002u, {}), &subs, &err)); QCOMPARE(subs, QList<quint32>({2}));     // pointer-auth ABI bits masked
        QVERIFY(MachO::arm64Subtypes(thinWith(3, {}, 0x01000007), &subs, &err)); QVERIFY(subs.isEmpty());               // x86_64: no arm64 slice
        const QByteArray fat3 = fat({{kArm64, 0, thin(0, {})}, {kArm64, 0x80000002u, thin(2, {})}, {0x01000007, 3, thinWith(3, {}, 0x01000007)}});
        QVERIFY(MachO::arm64Subtypes(fat3, &subs, &err)); QCOMPARE(subs, QList<quint32>({0, 2}));
        QVERIFY(!MachO::arm64Subtypes(fat3.left(30), &subs, &err));                  // arch table cut short
        QByteArray many; put32(many, 0xcafebabe, true); put32(many, 17, true); QVERIFY(!MachO::arm64Subtypes(many + QByteArray(400, 0), &subs, &err));
        QVERIFY(!MachO::arm64Subtypes("#!/bin/sh", &subs, &err)); QVERIFY(!MachO::arm64Subtypes("", &subs, &err));
    }
    void encryptionState_data() {
        QTest::addColumn<QByteArray>("image");
        QTest::addColumn<int>("expected");
        const int none = int(MachO::Encryption::None), yes = int(MachO::Encryption::Encrypted), unknown = int(MachO::Encryption::Unknown);
        const int noCode = int(MachO::Encryption::NoCode);
        const QByteArray plain = thinWith(0, {cryptCmd(0)}), locked = thinWith(0, {dylibCmd(kA), cryptCmd(1)});
        QTest::newRow("cryptid 0") << plain << none;
        QTest::newRow("cryptid 1") << locked << yes;
        QTest::newRow("no such command") << thin(0, {kA}) << none;
        QTest::newRow("32-bit command, 0") << thinWith(0, {cryptCmd(0, 0x21)}) << none;
        QTest::newRow("32-bit command, 1") << thinWith(0, {cryptCmd(1, 0x21)}) << yes;
        QTest::newRow("a later command is encrypted") << thinWith(0, {cryptCmd(0), cryptCmd(1)}) << yes;
        QTest::newRow("fat, plain") << fat({{kArm64, 0, plain}}) << none;
        QTest::newRow("fat, one slice encrypted") << fat({{kArm64, 0, plain}, {kArm64, 2, thinWith(2, {cryptCmd(1)})}}) << yes;
        QTest::newRow("fat, x86_64 slice ignored") << fat({{0x01000007, 3, thinWith(3, {cryptCmd(1)}, 0x01000007)}, {kArm64, 0, plain}}) << none;
        QTest::newRow("fat, one slice broken") << fat({{kArm64, 0, plain}, {kArm64, 2, thin(2, {kA}).left(40)}}) << unknown;
        QTest::newRow("fat, subtype disagrees") << fat({{kArm64, 2, plain}}) << unknown;
        QTest::newRow("fat, no arm64") << fat({{0x01000007, 3, thinWith(3, {}, 0x01000007)}}) << noCode;
        QTest::newRow("thin, not arm64") << thinWith(3, {cryptCmd(0)}, 0x01000007) << noCode;
        QTest::newRow("not Mach-O") << QByteArray("#!/bin/sh") << unknown;
        QTest::newRow("empty") << QByteArray() << unknown;
        QTest::newRow("truncated header") << plain.left(20) << unknown;
        QTest::newRow("truncated command") << plain.left(plain.size() - 8) << unknown;
        // Without the minimum, the next command's first word would be read as a cryptid that is not 0.
        QTest::newRow("64-bit command too small") << thinWith(0, {cryptCmd(1, 0x2c, 16), dylibCmd(kA)}) << unknown;
        QTest::newRow("32-bit command too small") << thinWith(0, {cryptCmd(1, 0x21, 16), dylibCmd(kA)}) << unknown;
        QByteArray noCommands = thinWith(0, {cryptCmd(1)}), oneLess = locked;
        patch32(noCommands, 16, 0); patch32(oneLess, 16, 1); // ncmds, sizeofcmds unchanged
        QTest::newRow("ncmds 0 hides the command") << noCommands << unknown;
        QTest::newRow("ncmds one low hides the command") << oneLess << unknown;
        QTest::newRow("fat, two slices of one subtype") << fat({{kArm64, 0, plain}, {kArm64, 0, locked}}) << unknown;
        QTest::newRow("fat, slices overlap") << fat({{kArm64, 0, plain, 100}, {kArm64, 2, plain, 100 + int(plain.size()) - 10}}) << unknown;
        QTest::newRow("command size below header") << thinWith(0, {QByteArray::fromHex("2c00000000000000")}) << unknown;
    }
    void encryptionState() {
        QFETCH(QByteArray, image); QFETCH(int, expected);
        QString error;
        const MachO::Encryption state = MachO::encryption(image, {MachO::kCpuArm64}, &error);
        QCOMPARE(int(state), expected);
        if (state == MachO::Encryption::Unknown) QVERIFY(!error.isEmpty());
        if (state == MachO::Encryption::None) QVERIFY2(error.isEmpty(), qPrintable(error));
    }
    void theSliceThisComputerRunsDecides_data() {
        QTest::addColumn<QByteArray>("image"); QTest::addColumn<int>("onArm"); QTest::addColumn<int>("onIntel");
        const int none = int(MachO::Encryption::None), yes = int(MachO::Encryption::Encrypted), noCode = int(MachO::Encryption::NoCode);
        for (const bool locked : {false, true}) {
            const QByteArray arm = thinWith(0, {cryptCmd(locked)}), intel = thinWith(3, {cryptCmd(!locked)}, MachO::kCpuX86_64);
            const FatSlice a{MachO::kCpuArm64, 0, arm}, x{MachO::kCpuX86_64, 3, intel};
            const int ofArm = locked ? yes : none, ofIntel = locked ? none : yes;
            const QByteArray name = locked ? "arm64 encrypted" : "x86_64 encrypted";
            QTest::newRow(name + ", arm64 first") << fat({a, x}) << ofArm << ofIntel;
            QTest::newRow(name + ", x86_64 first") << fat({x, a}) << ofArm << ofIntel;
            QTest::newRow(name + ", thin arm64") << arm << ofArm << noCode;
            QTest::newRow(name + ", thin x86_64") << intel << ofIntel << ofIntel;
            QTest::newRow(name + ", only x86_64 in a fat file") << fat({x}) << ofIntel << ofIntel;
        }
        QByteArray i386 = thinWith(3, {}, 7);
        patch32(i386, 0, 0xfeedface);
        QTest::newRow("thin i386") << i386 << noCode << noCode;
        QTest::newRow("fat i386") << fat({{7, 3, i386}}) << noCode << noCode;
    }
    void theSliceThisComputerRunsDecides() {
        QFETCH(QByteArray, image); QFETCH(int, onArm); QFETCH(int, onIntel);
        QString error;
        QCOMPARE(int(MachO::encryption(image, {MachO::kCpuArm64, MachO::kCpuX86_64}, &error)), onArm);
        error.clear();
        QCOMPARE(int(MachO::encryption(image, {MachO::kCpuX86_64}, &error)), onIntel);
        QCOMPARE(error.isEmpty(), onIntel != int(MachO::Encryption::NoCode));
    }
    void platformOfTheSlicesThatRun_data() {
        QTest::addColumn<QByteArray>("image"); QTest::addColumn<int>("onArm"); QTest::addColumn<int>("onIntel");
        const int mac = int(MachO::Platform::Mac), ios = int(MachO::Platform::Ios), other = int(MachO::Platform::Other), broken = -1;
        const int noCode = -2;
        auto row = [](const QByteArray &name, const QByteArray &image, int onArm, int onIntel) { QTest::newRow(name) << image << onArm << onIntel; };
        const QList<QPair<quint32, int>> builds{{1, mac}, {6, mac}, {2, ios}, {7, ios}, {3, other}, {4, other}, {10, other}};
        for (const auto &[platform, expected] : builds)
            row("build version " + QByteArray::number(platform), thinWith(0, {buildVersionCmd(platform)}), expected, noCode);
        const QList<QPair<quint32, int>> minimums{{0x24, mac}, {0x25, ios}, {0x2f, other}, {0x30, other}};
        for (const auto &[cmd, expected] : minimums)
            row("version min " + QByteArray::number(cmd, 16), thinWith(0, {versionMinCmd(cmd)}), expected, noCode);
        row("none named", thin(0, {kA}), mac, noCode);
        row("macOS and Catalyst", thinWith(0, {buildVersionCmd(1), buildVersionCmd(6)}), mac, noCode);
        row("iOS and macOS", thinWith(0, {versionMinCmd(0x25), buildVersionCmd(1)}), mac, noCode);
        row("tvOS and macOS", thinWith(0, {versionMinCmd(0x2f), buildVersionCmd(1)}), mac, noCode);
        const QByteArray phone = thinWith(0, {buildVersionCmd(2)}), intel = thinWith(3, {buildVersionCmd(1)}, MachO::kCpuX86_64);
        row("iOS arm64 beside macOS x86_64", fat({{MachO::kCpuArm64, 0, phone}, {MachO::kCpuX86_64, 3, intel}}), ios, mac);
        row("one arm64 slice for iOS", fat({{MachO::kCpuArm64, 0, thinWith(0, {buildVersionCmd(1)})}, {MachO::kCpuArm64, 2, thinWith(2, {buildVersionCmd(2)})}}), ios, noCode);
        row("the first arm64 slice for iOS", fat({{MachO::kCpuArm64, 0, phone}, {MachO::kCpuArm64, 2, thinWith(2, {buildVersionCmd(1)})}}), ios, noCode);
        row("build version too small", thinWith(0, {QByteArray::fromHex("32000000100000000100000000000000")}), broken, noCode);
        row("version min too small", thinWith(0, {QByteArray::fromHex("2400000008000000")}), broken, noCode);
        row("truncated command", phone.left(phone.size() - 8), broken, noCode);
    }
    void platformOfTheSlicesThatRun() {
        QFETCH(QByteArray, image); QFETCH(int, onArm); QFETCH(int, onIntel);
        const QList<QPair<QList<quint32>, int>> computers{{{MachO::kCpuArm64, MachO::kCpuX86_64}, onArm}, {{MachO::kCpuX86_64}, onIntel}};
        for (const auto &[cpus, expected] : computers) {
            QString error;
            MachO::Platform platform = MachO::Platform::Other;
            const MachO::Encryption state = MachO::encryption(image, cpus, &error, &platform);
            QCOMPARE(int(state), int(expected == -2 ? MachO::Encryption::NoCode : expected == -1 ? MachO::Encryption::Unknown : MachO::Encryption::None));
            if (expected >= 0) QCOMPARE(int(platform), expected);
        }
    }
    void magicBytesDecideWhetherAFileIsMachO() {
        for (const char *magic : {"\xfe\xed\xfa\xce", "\xce\xfa\xed\xfe", "\xfe\xed\xfa\xcf", "\xcf\xfa\xed\xfe",
                                  "\xca\xfe\xba\xbe", "\xbe\xba\xfe\xca", "\xca\xfe\xba\xbf", "\xbf\xba\xfe\xca"})
            QVERIFY(MachO::hasMachOMagic(QByteArray(magic, 4) + "rest"));
        QVERIFY(!MachO::hasMachOMagic("")); QVERIFY(!MachO::hasMachOMagic("\xfe\xed\xfa"));
        QVERIFY(!MachO::hasMachOMagic("<?xml version")); QVERIFY(!MachO::hasMachOMagic("bplist00")); QVERIFY(!MachO::hasMachOMagic(QByteArray(8, 0)));
    }
};
QTEST_APPLESS_MAIN(MachOTest)
#include "macho_test.moc"
