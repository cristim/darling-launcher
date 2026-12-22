// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QHash>
#include <QJsonObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <functional>
#include <limits>
namespace LauncherReleases {
using Cancelled = std::function<bool()>;
constexpr const char *repository = "VibeDarling/darling";
// The CI release contract: tag vYYYY.MM.DD-<sha7>[-rN], manifest.json with artifacts keyed by `uname -m`.
struct Artifact { QString file, url, sha256, installRoot, launcher; qint64 size = 0, unpackedSize = 0; };
struct Selection { QString tag; Artifact artifact; QString error; bool valid() const { return error.isEmpty(); } };
constexpr const char *installRoot = "usr/local";
constexpr const char *launcherPath = "usr/local/bin/darling";
constexpr const char *runtimeMarker = "usr/local/libexec/darling/private/etc";
// Also guards runtime directory names: only tags pass.
bool validTag(const QString &tag);
// How a runtime is laid out in its archives and which members and links it may hold.
struct Layout {
    const char *root, *launcher, *marker;
    QString (*linkError)(const QString &link, const QString &target);
    // Several archives merge into one tree: "./" entries are allowed, only folders may repeat, no symlink may be an
    // ancestor of any member, and a setuid, setgid or sticky bit is refused unless listed in specialBits.
    bool merged = false;
    QHash<QString, unsigned> specialBits = {};
};
const Layout &runtimeLayout();
// darlinghq nightly archives (opt/darling). specialBits are what the 20261221 build carries; the installer clears them.
const Layout &nightlyLayout();
// `uname -m` (aarch64, x86_64); the manifest keys are never aliased.
QString hostArchitecture();
// Selects this architecture's artifact from a releases/latest document and its manifest.json. Drafts,
// prereleases (unless allowPrerelease), unknown schemas, a missing architecture, a manifest that
// disagrees with the release or the API digest, install_root/launcher other than the fixed values, a size that
// is not positive, and a url that is not https on github.com or objects.githubusercontent.com are errors.
Selection select(const QJsonObject &release, const QJsonObject &manifest, const QString &arch, bool allowPrerelease);
// Trust root for prebuilt runtimes: only builds attested by this workflow install, and only from the pinned
// `repository` (DESIGN sec 6). Accepting a fork's workflow or repo must be an explicit, user-visible exception.
constexpr const char *signerWorkflow = "VibeDarling/darling/.github/workflows/release-binaries.yml";
// Only master builds count: a workflow edited on another branch can sign anything. Prereleases dispatched from
// another ref (DESIGN sec 5) therefore fail verification even with allowPrerelease; accepting one needs the
// same explicit, user-visible exception as a fork.
constexpr const char *signerSourceRef = "refs/heads/master";
// Runs `gh attestation verify <archive> --repo <repo> --signer-workflow <signerWorkflow> --source-ref <signerSourceRef>
// --deny-self-hosted-runners`. Empty string = verified; any <repo> other than the pinned `repository` is refused.
// Empty when the attestation verifies and every attested source commit starts with the sha7 in the tag.
QString attestedSourceError(const QByteArray &verifyOutput, const QString &tag);
QString verifyAttestation(const QString &gh, const QString &archive, const QString &repo, const QString &tag, Cancelled cancelled = {});
// Removes .archive-* copies left by a killed install when no other install holds .archive.lock, then copies the
// archive into a private 0700 folder under runtimesRoot, then verifies the digest and attestation of
// that copy and vets the member list (relative paths under usr/local only, no device or
// hard-link members, nothing written through a symlink, no symlink at usr/local/bin/darling, the private/etc
// marker or any of their parents), then extracts and checks extractedTreeError before moving it
// into <runtimesRoot>/<tag>. Symlink targets must pass symlinkTargetError.
// Extraction goes to <tag>.partial, created with an exclusive mkdir, so one install of a tag runs at a time;
// a failed install removes the .partial it created and never one that already existed.
// A killed install that left <tag>.partial or .archive-* behind is cleaned up by the next install that finds no other
// running (it holds .archive.lock exclusively).
// unpackedSize is manifest.json's unpacked_size: the listed regular-file bytes may not exceed it, and extraction is
// stopped once the files written exceed it by more than extractionSlack.
enum class InstallStatus { Installed, Cancelled, Failed };
// error is empty exactly when status is Installed. A cancel after the launcher is in place still returns Installed.
// Cancelled: polled from the installing thread and must be cheap; once it has returned true the install is treated as
// cancelled, and the status is Cancelled if the install then failed.
struct InstallResult { InstallStatus status = InstallStatus::Failed; QString error; };
InstallResult installArchive(const QString &archive, const QString &sha256, const QString &runtimesRoot, const QString &tag, const QString &gh, const QString &repo, qint64 unpackedSize, Cancelled cancelled = {});
// CI computes unpacked_size as the sum of regular-file sizes, so a correct archive never needs this; it only
// absorbs rounding in a future packer.
constexpr qint64 extractionSlack = 1 << 20;
// Why <dir> is not a self-contained runtime, or "": usr/local, the launcher and the private/etc marker must
// resolve to themselves inside <dir>, so no symlinked component can point elsewhere, and the launcher must be a
// regular file with one link and no setuid/setgid bit.
QString runtimeLayoutError(const QString &dir, const Layout &layout = runtimeLayout());
// Re-checks what tar actually wrote, independent of the listing: only usr/local/**, only regular files with
// one link and no setuid/setgid bit, folders with u+rwx, and symlinks passing symlinkTargetError, then
// runtimeLayoutError.
QString extractedTreeError(const QString &dir, Cancelled cancelled = {}, const Layout &layout = runtimeLayout());
// Why a symlink at <link> (relative to the runtime folder) must not point at <target>, or "". Absolute targets
// must match the allow-list of the released image exactly; relative ones may only climb with leading ".." and
// must stay in usr/local.
QString symlinkTargetError(const QString &link, const QString &target);
// nightlyLayout's link policy: relative links as above within opt/darling; absolute ones only below
// libexec/darling and only to the guest paths the real archive uses. Host code must never follow them.
QString nightlySymlinkError(const QString &link, const QString &target);
// Takes `tar --zstd --quoting-style=escape --numeric-owner -tv` lines; returns why the archive is unsafe, or "".
// A line that does not parse (including a non-numeric owner) is refused.
// Members (files, folders, symlinks) an archive may list: the pilot image has 41200, so this
// leaves room to grow while bounding the work and inodes a hostile archive can cost.
constexpr qint64 maxArchiveMembers = 200000;
// The longest path in the real nightly is 206 bytes.
constexpr qint64 maxMemberPathBytes = 1024;
// regularBytes, when given, receives the sum of the listed regular-file sizes.
QString vetMembers(const QStringList &verboseListing, qint64 *regularBytes = nullptr, Cancelled cancelled = {});
// vetMembers over the listings of every archive that is extracted into one tree.
QString vetArchives(const Layout &layout, const QList<QStringList> &listings, qint64 *regularBytes = nullptr, Cancelled cancelled = {});

// The steps of an install, shared with the nightly installer.
// The whole environment of tar and its decompressor. The fixed locale means whether a non-ASCII name is escaped
// (and refused) does not depend on the user's LANG.
QProcessEnvironment tarEnvironment();
// Waits for a started process; bounded in time and output, and cancellable.
QString finish(QProcess &process, int timeout, const Cancelled &cancelled, QByteArray *output = nullptr);
// Copies source to copy (created exclusively) and returns the SHA-256 of the bytes copied, so every later step
// reads exactly the bytes that were hashed. The final component of source must not be a symlink.
QString copyAndHash(const QString &source, const QString &copy, QString *error, const Cancelled &cancelled, qint64 maxBytes = std::numeric_limits<qint64>::max());
// Removes leftovers of killed installs when no other install runs, then holds <runtimesRoot>/.archive.lock shared
// for the lifetime of lock. what names this install in the error.
struct RuntimesLock {
    int fd = -1;
    RuntimesLock() = default;
    ~RuntimesLock();
    Q_DISABLE_COPY(RuntimesLock)
};
QString lockRuntimes(const QString &runtimesRoot, const QString &what, RuntimesLock &lock);
// Runs `tar <arguments> -C staging` without ownership or permissions, stopping once the regular files below
// staging exceed limit bytes.
QString extractInto(const QStringList &arguments, const QString &staging, qint64 limit, const Cancelled &cancelled);
// Removes a staging folder, including read-only folders in it, without following symlinks.
bool removeStaging(const QString &staging);
// Writes out the filesystem holding dir, so that a rename cannot reach disk before the files it publishes.
bool syncFilesystem(const QString &dir);
}
