// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QProcessEnvironment>
#include <QString>
#include "nightlyruntime.h"

// The environment for a guest run: no DYLD_* variable from the launcher's own environment reaches Darling, and a
// prefix that asked for the dyld cache gets exactly the two variables below and nothing else.
namespace LaunchEnv {
extern const char *const kSplitDirVar;  // DYLD_SHARED_CACHE_SPLIT_DIR: the store directory as the guest sees it
extern const char *const kPolicyVar;    // DYLD_SHARED_CACHE_SPLIT_POLICY: the policy file as the guest sees it

// Maintenance runs (prefix checks, repair, shutdown, shell, Brewfile): only strips DYLD_*. The cache variables apply to
// the user's app launch alone, because dyld picks the cache file by each process's architecture and halts when the
// directory has none for it, so every guest process of an arm64 tool would otherwise be at risk.
void stripDyld(QProcessEnvironment *env);
// Darling hands its environment to launchd and every app: drops all but what running one needs, so that tokens in the
// launcher's environment do not leak into them. It does not keep an app from reading the user's files.
void keepForApps(QProcessEnvironment *env);
// The same filter for a bash script: collects what passes, as NAME=value, in the array "kept" (for `env -i`).
QString keepForAppsShell();

// The environment of one guest run. A maintenance run only strips DYLD_*. An app launch gets the cache variables when
// the prefix asked for the cache AND the app's executable will run as arm64e: dyld picks the cache file by the
// process's own subtype and halts when the directory has none for it, and the cache is arm64e. When the subtype cannot
// be determined, or the executable has an arm64 slice as well (which one runs is not known here), the variables are
// withheld and *note says why; the caller logs it. Child processes still inherit the variables, so the cache needs a
// dyld that continues without a cache when the file for a process's arch is missing.
enum class RunKind { Maintenance, App };
// The arm64e rule on its own: true when the executable (relative to the prefix) has exactly one arm64 slice and it is
// arm64e. Otherwise *note says why the cache would be withheld. Reads the file only; used by forRun and by the settings UI.
bool appRunsAsArm64e(const QString &prefix, const QString &executableRel, QString *note);
bool forRun(RunKind kind, QProcessEnvironment *env, const QString &prefix, const QString &storeRoot, const QString &executableRel,
            QString *error, QString *note);

// Whether a run may start the prefix, or only stops what is running in it.
enum class Purpose { Start, Stop };

// Every run of the selected Darling goes through this. It calls keepForApps() and points *env at the selected runtime and prefix. A nightly gets DARLING_ROOTLESS and loses
// DARLING_NONROOT; the mode switches of other runtimes are left as they are. Fails, leaving *env untouched, for an unusable nightly, and for
// a Start of a prefix that needs an update, which is then also described in *update.
bool useRuntime(Purpose purpose, QProcessEnvironment *env, const QString &launcher, const QString &runtimeRoot, const QString &prefix,
                QString *error, NightlyRuntime::PrefixUpdate *update = nullptr);

// Removes every DYLD_* variable from *env, then, when the prefix's dyld-cache config wants the cache, sets the two
// variables. Fails loudly (and leaves *env untouched) when the config is invalid, the store is not complete, or the
// policy file does not match the config; the caller must not start the guest then. An empty prefix only strips.
bool guestEnvironment(QProcessEnvironment *env, const QString &prefix, const QString &storeRoot, QString *error);
}
