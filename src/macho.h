// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// Minimal reader for 64-bit Mach-O images (thin or fat): the dependent-library names of the arm64 code, and whether
// the code that would run is encrypted.
// Input is untrusted: every size and offset is bounded and rejected loudly.
namespace MachO {
constexpr quint32 kSubtypeArm64 = 0;
constexpr quint32 kSubtypeArm64e = 2;
constexpr quint32 kCpuArm64 = 0x0100000c;
constexpr quint32 kCpuX86_64 = 0x01000007;

// True when the first four bytes are a Mach-O or fat magic in either byte order (including FAT_MAGIC_64). Any file that
// starts with one is treated as executable code, whatever its name; 0xcafebabe also matches Java classes on purpose.
bool hasMachOMagic(const QByteArray &head);

struct Dependency {
    QString installName;
    bool weak = false; // LC_LOAD_WEAK_DYLIB: the image still loads when this one is absent
};
struct Dependencies {
    QList<Dependency> dependencies; // in load-command order, duplicates kept
    quint32 subtype = 0;      // masked cpusubtype of the slice that was read
    bool usedFallback = false; // the preferred subtype was absent and another arm64 slice was read
};

// Picks the arm64 slice whose masked cpusubtype == preferredSubtype. Another arm64 slice is used
// only when allowFallback is set.
bool readDependencies(const QByteArray &image, quint32 preferredSubtype, bool allowFallback,
                      Dependencies *out, QString *error);

// The masked cpusubtypes of the arm64 slices named by the first bytes of a thin or fat image (the arch table or the
// header is enough). Empty for an image with no arm64 slice. Fails on anything that is not a Mach-O.
bool arm64Subtypes(const QByteArray &head, QList<quint32> *subtypes, QString *error);

// The cputypes Darling can run on this computer, the one a launch takes first. On arm64 mldr takes the arm64 slice and
// otherwise x86_64, which needs a runtime built with FEXCore.
QList<quint32> hostCpus();

enum class Encryption { None, Encrypted, Unknown, NoCode };
// What the slices that would run are made for. Mac: macOS or Mac Catalyst, or no platform named (an old Mac program).
// Ios or Other: a slice names platforms and none of them is one of those two.
enum class Platform { Mac, Ios, Other };
// Whether the code of a thin or fat image that would run is encrypted (LC_ENCRYPTION_INFO[_64] with cryptid != 0), from
// the headers only. That code is the slices of the first cputype in `cpus` the image has; all of them are read: one
// encrypted slice makes the image Encrypted, even when another one is broken, and *error may then be set. None needs all
// of them to be well formed; a malformed image is Unknown and one without code for any of `cpus` is NoCode, both with
// the reason in *error. *platform is read in the same walk and means something only with None.
Encryption encryption(const QByteArray &image, const QList<quint32> &cpus, QString *error, Platform *platform = nullptr);

using Resolver = std::function<std::optional<QByteArray>(const QString &installName)>;
struct Closure {
    QStringList installNames;       // breadth-first discovery order, root excluded
    QStringList unresolved;         // absolute names the resolver had no image for
    QStringList unresolvableRelative; // @rpath/@loader_path/@executable_path and other non-absolute names
};
// Walks the dependency graph from root. Fails when a node or depth cap is hit or any image is malformed.
bool dependencyClosure(const QByteArray &root, const Resolver &resolve, quint32 preferredSubtype,
                       bool allowFallback, Closure *out, QString *error);
}
