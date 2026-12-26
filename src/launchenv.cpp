// SPDX-License-Identifier: GPL-3.0-or-later
#include "launchenv.h"
#include "core.h"
#include "dyldcacheconfig.h"
#include "dyldcachestore.h"
#include "log.h"
#include "macho.h"
#include "nightlyruntime.h"
#include "safefs.h"
#include <QFileInfo>
#include <algorithm>

namespace LaunchEnv {
const char *const kSplitDirVar = "DYLD_SHARED_CACHE_SPLIT_DIR";
const char *const kPolicyVar = "DYLD_SHARED_CACHE_SPLIT_POLICY";

void stripDyld(QProcessEnvironment *env) {
    for (const QString &name : env->keys()) if (name.startsWith("DYLD_")) env->remove(name);
}

namespace {
// The one source of the rules of keepForApps() and keepForAppsShell(). A name with a secret word, in any case,
// never passes.
const char *const kSecretWords = "TOKEN SECRET PASS CRED KEY";
const char *const kNames =
    "PATH HOME USER LOGNAME SHELL LANG LANGUAGE TZ TERM TMPDIR "
    "DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_RUNTIME_DIR XDG_SESSION_TYPE XDG_CURRENT_DESKTOP XDG_CONFIG_HOME "
    "GDK_SCALE DRI_PRIME XMODIFIERS DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS PULSE_SERVER PULSE_RUNTIME_PATH PULSE_COOKIE "
    "KRB5_CONFIG SSL_CERT_FILE SSL_CERT_DIR DTAPE_LOG_SAFE_STUBS";
// Darling's, the graphics stack's and the user's own switches.
const char *const kPrefixes = "LC_ DARLING_ DSERVER_ OBJC_ MTL_ METAL_ VK_ LIBGL_ MESA_ GALLIUM_ __GL_ __GLX_ __NV_ __EGL_ INDIUM_ PIPEWIRE_ ALSA_ XKB_ XCURSOR_ DYLD_";
// Only without "@" in the value, which may hold a password.
const char *const kProxies = "http_proxy https_proxy no_proxy all_proxy HTTP_PROXY HTTPS_PROXY NO_PROXY ALL_PROXY";

QStringList words(const char *list) { return QString::fromLatin1(list).split(' '); }
}

void keepForApps(QProcessEnvironment *env) {
    const QStringList secrets = words(kSecretWords), names = words(kNames), prefixes = words(kPrefixes), proxies = words(kProxies);
    int dropped = 0;
    for (const QString &name : env->keys()) {
        const auto in = [&name](const QString &word) { return name.contains(word, Qt::CaseInsensitive); };
        const auto starts = [&name](const QString &prefix) { return name.startsWith(prefix); };
        if (std::none_of(secrets.begin(), secrets.end(), in)
            && (names.contains(name) || std::any_of(prefixes.begin(), prefixes.end(), starts)
                || (proxies.contains(name) && !env->value(name).contains('@')))) continue;
        env->remove(name);
        ++dropped;
    }
    if (dropped) LauncherLog::write("launch", QString::number(dropped) + " environment variables were not passed to Darling");
}

QString keepForAppsShell() {
    // Values are only expanded, never read as lines: they may hold line breaks.
    return "kept=()\n"
           "for name in $(compgen -e); do\n"
           "  case ${name^^} in *" + words(kSecretWords).join("*|*") + "*) continue ;; esac\n"
           "  case $name in\n"
           "    " + words(kNames).join('|') + '|' + words(kPrefixes).join("*|") + "*) ;;\n"
           "    " + words(kProxies).join('|') + ") case ${!name} in *@*) continue ;; esac ;;\n"
           "    *) continue ;;\n"
           "  esac\n"
           "  kept+=(\"$name=${!name}\")\n"
           "done\n";
}

bool useRuntime(Purpose purpose, QProcessEnvironment *env, const QString &launcher, const QString &runtimeRoot, const QString &prefix,
                QString *error, NightlyRuntime::PrefixUpdate *update) {
    const QString broken = NightlyRuntime::error(launcher);
    if (!broken.isEmpty()) return LauncherCore::fail(error, broken);
    const auto needed = purpose == Purpose::Start ? NightlyRuntime::prefixUpdate(launcher, prefix) : NightlyRuntime::PrefixUpdate{};
    if (update) *update = needed;
    if (needed.needed()) return LauncherCore::fail(error, needed.message(prefix));
    const bool nightly = !NightlyRuntime::id(launcher).isEmpty();
    keepForApps(env);
    env->remove("DARLING_INSTALL_PREFIX");
    // A nightly's root comes from its own launcher: a saved runtime root may belong to another runtime.
    const QString root = nightly ? QFileInfo(QFileInfo(launcher).absolutePath()).absolutePath() : runtimeRoot;
    if (!root.isEmpty()) env->insert("DARLING_INSTALL_PREFIX", root);
    // Only a nightly's mode is decided here; other runtimes get the user's own switches.
    if (nightly) { env->remove("DARLING_NONROOT"); env->insert("DARLING_ROOTLESS", "1"); }
    env->insert("DPREFIX", prefix);
    return true;
}

bool guestEnvironment(QProcessEnvironment *env, const QString &prefix, const QString &storeRoot, QString *error) {
    using LauncherCore::fail;
    QString splitDir;
    if (!prefix.isEmpty()) {
        DyldCacheConfig config;
        if (!DyldCacheConfigFile::load(prefix, &config, error)) return false;
        if (DyldCacheConfigFile::wantsCache(config)) {
            if (!DyldCacheStore::checkPrivate(storeRoot, config.store, error)) return false;
            const auto st = DyldCacheStore::status(storeRoot, config.store);
            if (st.state != StoreState::Ready)
                return fail(error, "The dyld cache store for this prefix is not usable (" + (st.detail.isEmpty() ? QStringLiteral("not copied yet") : st.detail) + "). Copy it again or turn the cache off for this prefix.");
            QByteArray policy; bool exists = false;
            if (!SafeFs::readFile(prefix, ".darling-launcher/dyld-cache.policy", 256 * 1024, &policy, &exists, error)) return false;
            if (!exists || policy != DyldCacheConfigFile::renderPolicy(config.served))
                return fail(error, "The dyld cache policy file does not match the prefix settings. Save the dyld cache settings for this prefix again.");
            if (!DyldCacheStore::guestDir(storeRoot, config.store, &splitDir, error)) return false;
        }
    }
    stripDyld(env);
    if (!splitDir.isEmpty()) {
        env->insert(kSplitDirVar, splitDir);
        env->insert(kPolicyVar, DyldCacheConfigFile::kGuestPolicyPath);
    }
    return true;
}

bool appRunsAsArm64e(const QString &prefix, const QString &executableRel, QString *note) {
    QByteArray head; qint64 size = 0; QString why; QList<quint32> subtypes;
    const bool known = !executableRel.isEmpty() && DyldCacheStore::readHead(prefix, executableRel, 4096, &head, &size, &why)
                       && MachO::arm64Subtypes(head, &subtypes, &why);
    if (known && subtypes == QList<quint32>{MachO::kSubtypeArm64e}) { note->clear(); return true; }
    *note = known ? (subtypes.isEmpty() ? QStringLiteral("The app is not an arm64 image") : QStringLiteral("The app can run as a non-arm64e slice"))
                  : "The app's architecture could not be determined: " + (why.isEmpty() ? QStringLiteral("no executable given") : why);
    *note += ", so the dyld cache is not used for this launch.";
    return false;
}

bool forRun(RunKind kind, QProcessEnvironment *env, const QString &prefix, const QString &storeRoot, const QString &executableRel,
            QString *error, QString *note) {
    note->clear();
    if (kind == RunKind::Maintenance) { stripDyld(env); return true; }
    if (!guestEnvironment(env, prefix, storeRoot, error)) return false;
    if (!env->contains(kSplitDirVar)) return true;
    if (!appRunsAsArm64e(prefix, executableRel, note)) stripDyld(env);
    return true;
}
}
