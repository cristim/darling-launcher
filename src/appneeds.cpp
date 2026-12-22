// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneeds.h"
#include "core.h"
#include "libraries.h"
#include "safefs.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace AppNeeds {
const QList<KnownNeed> &knownNeeds() {
    static const QList<KnownNeed> table{
        {"Assertion failed: (stat(path, &stat_data) == 0), function _open_and_mmap_for_reading, file LanguageIdentifier.c",
         {"langid", "usr/share/langid", "usr/share/langid", true}},
    };
    return table;
}

namespace {
// The text after `label` on the next non-blank line when that line starts with it, else empty; `at` moves onto it.
QString following(const QStringList &lines, qsizetype *at, const QString &label) {
    for (qsizetype i = *at + 1; i < lines.size(); ++i) {
        const QString line = lines[i].trimmed();
        if (line.isEmpty()) continue;
        if (!line.startsWith(label)) return {};
        *at = i;
        return line.mid(label.size()).trimmed();
    }
    return {};
}
}

QList<Finding> parseLog(const QString &text) {
    // Line by line, not one expression over the whole log: a hostile log must not be able to stall the matching.
    static const QRegularExpression framework(R"((?<![A-Za-z0-9_./-])([A-Za-z0-9_]+) framework bundle could not be found)");
    const QString missing = "Library not loaded:";
    const QStringList lines = text.split('\n');
    QList<Finding> found;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString &line = lines[i];
        const qsizetype at = line.indexOf(missing);
        if (at >= 0) {
            Finding f{Finding::Library, line.mid(at + missing.size()).trimmed(), {}, {}, false, line.trimmed()};
            f.referencedFrom = following(lines, &i, "Referenced from:");
            if (!f.referencedFrom.isEmpty()) f.reason = following(lines, &i, "Reason:");
            while (!f.reason.isEmpty() && i + 1 < lines.size() && lines[i + 1].startsWith('\t'))
                f.wrongArch = lines[++i].contains("no matching architecture") || f.wrongArch;
            found << f; // also without a name: dyld still reported something missing
            continue;
        }
        const auto match = framework.match(line);
        if (match.hasMatch()) found << Finding{Finding::Framework, match.captured(1), {}, {}, false, line.trimmed()};
        for (const KnownNeed &need : knownNeeds())
            if (line.contains(need.line)) found << Finding{Finding::Data, need.resource.name, {}, {}, false, line.trimmed()};
    }
    return found;
}

// Names and lines come from the app and from files a guest can write, paths from the volume.
QString printable(const QString &text, int max) {
    QString out = text.left(max);
    for (qsizetype i = 0; i < out.size(); ++i) { // by code point: a character outside the first 64K is two units
        const bool pair = out[i].isHighSurrogate() && i + 1 < out.size() && out[i + 1].isLowSurrogate();
        const char32_t c = pair ? QChar::surrogateToUcs4(out[i], out[i + 1]) : out[i].unicode();
        if (!QChar::isPrint(c) || QChar::category(c) == QChar::Separator_Line || QChar::category(c) == QChar::Separator_Paragraph) {
            out[i] = '?';
            if (pair) out[i + 1] = '?';
        }
        if (pair) ++i;
    }
    return out;
}

namespace {
using LauncherCore::fail;
using LauncherCore::within;
using FrameworkResources::Plan;

// The last kMaxLogBytes of a regular file; opening never blocks on a pipe or device.
bool readLog(const QString &path, QString *text, bool *truncated, QString *error) {
    SafeFs::Fd fd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    struct stat st;
    if (fd.fd < 0 || ::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode)) return fail(error, "Cannot read the log, or it is not a regular file: " + path);
    *truncated = st.st_size > kMaxLogBytes;
    QByteArray bytes(qsizetype(qMin<qint64>(st.st_size, kMaxLogBytes + 1)), Qt::Uninitialized); // one extra: was the cut at a line end?
    if (!SafeFs::preadFull(fd.fd, bytes.data(), bytes.size(), st.st_size - bytes.size())) return fail(error, "Cannot read the log: " + path);
    if (*truncated) { // drop the line the cut went through: half a name is another name
        const qsizetype end = bytes.indexOf('\n');
        bytes = end < 0 ? QByteArray() : bytes.mid(end + 1);
    }
    *text = QString::fromUtf8(bytes);
    return true;
}

bool onVolume(const QString &volume, const QString &rel) {
    const QString canonical = QFileInfo(volume + '/' + rel).canonicalFilePath();
    return !canonical.isEmpty() && within(canonical, QFileInfo(volume).canonicalFilePath());
}

void set(Item *item, const char *status, const QString &detail) {
    item->status = status;
    item->detail = detail;
}

// Whether the tree has `rel` in any letter case: the macOS volume may not tell the cases apart. Unknown counts as yes.
bool shipsInAnyCase(const QString &tree, const QString &rel) {
    if (LauncherCore::runtimeShips(tree, rel)) return true;
    QStringList at{tree};
    for (const QString &part : rel.split('/')) {
        QStringList next;
        for (const QString &dir : at) {
            const QFileInfo folder(dir);
            if (folder.isDir() && !folder.isReadable()) return true;
            for (const QString &name : QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
                if (name.compare(part, Qt::CaseInsensitive) == 0) next << dir + '/' + name;
        }
        if (next.isEmpty()) return false;
        at = next;
    }
    return true;
}

// Whether the volume reaches `rel` through a linked folder, such as a framework's Versions/Current.
bool linkedFolder(const QString &volume, const QString &rel) {
    for (qsizetype at = rel.indexOf('/'); at >= 0; at = rel.indexOf('/', at + 1))
        if (QFileInfo(volume + '/' + rel.left(at)).isSymLink()) return true;
    return false;
}

// True when the prefix has nothing at `rel`. Otherwise sets the item: a plain readable file behind plain folders is
// present, anything else is a conflict.
bool absentFromPrefix(const QString &prefix, const QString &rel, Item *item) {
    const QStringList parts = rel.split('/');
    QString path = prefix;
    for (int i = 0; i < parts.size(); ++i) {
        path += '/' + parts[i];
        struct stat st;
        if (::lstat(QFile::encodeName(path).constData(), &st) != 0) {
            if (errno == ENOENT) return true;
            set(item, "conflict", "cannot look at /" + parts.mid(0, i + 1).join('/') + " in the prefix");
            return false;
        }
        if (i + 1 < parts.size() ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
            set(item, "conflict", "a link or another kind of file is in the way in the prefix: /" + parts.mid(0, i + 1).join('/'));
            return false;
        }
    }
    qint64 size = 0;
    QString why;
    SafeFs::Fd file(SafeFs::openRead(prefix, rel, &size, &why));
    if (file.fd < 0) set(item, "conflict", why);
    else set(item, "present", "already in the prefix");
    return false;
}

// The names the lists of the volume's dyld cache hold, read on first use and kept for the rest of the check.
using CacheNames = std::optional<QSet<QByteArray>>;
bool cacheLists(const QString &volume, const QString &name, CacheNames *names) {
    if (!*names) {
        names->emplace();
        const QString folder = "System/Library/dyld";
        for (const QString &map : QDir(volume + '/' + folder).entryList({"dyld_shared_cache_*.map"}, QDir::Files)) {
            QFile file(volume + '/' + folder + '/' + map);
            if (!onVolume(volume, folder + '/' + map) || file.size() > kMaxCacheListBytes || !file.open(QIODevice::ReadOnly)) continue;
            while (!file.atEnd())
                if (const QByteArray line = file.readLine().trimmed(); line.startsWith('/')) (*names)->insert(line);
        }
    }
    return (*names)->contains(name.toUtf8());
}

void libraryStatus(const Request &r, bool volume, const Finding &f, CacheNames *cache, Item *item) {
    if (f.name.isEmpty()) return set(item, "unmapped", "dyld named no library");
    QString why;
    if (printable(f.name) != f.name || !Libraries::validInstallName(f.name, &why))
        return set(item, "unmapped", why.isEmpty() ? QString("not a library name the launcher can look for") : why);
    item->guestPath = f.name;
    const QString rel = f.name.mid(1);
    static const QRegularExpression framework(R"((^|/)[^/]+\.framework(?=/))");
    const auto match = framework.match(rel);
    const bool shipped = Libraries::isPinned(f.name, Qt::CaseInsensitive)
        || shipsInAnyCase(r.runtimeTree, match.hasMatch() ? rel.left(match.capturedEnd()) : rel);
    if (f.wrongArch)
        return set(item, "wrong_arch", shipped ? "no matching architecture, and Darling ships this itself: a runtime problem, not something to import"
                                               : "no matching architecture");
    if (!f.reason.startsWith("image not found"))
        return set(item, "load_failed", f.reason.isEmpty() ? QString("dyld printed no reason") : "dyld: " + f.reason);
    if (shipped) return set(item, "runtime", "Darling provides this or its whole framework; it is never imported over");
    if (!absentFromPrefix(r.prefix, rel, item)) return;
    if (!volume) return set(item, "volume_unavailable", "volume unavailable");
    if (!volumeLibrary(r.volume, f.name).isEmpty()) {
        // the resources bring the link along, and a library is never written through one
        if (linkedFolder(r.volume, rel)) return set(item, "unmapped", "the name goes through a linked folder, so it cannot be imported under that name");
        return set(item, "available", "a file on the macOS volume");
    }
    if (cacheLists(r.volume, f.name, cache)) return set(item, "cache_only", "listed in the volume's dyld cache, not a file on it");
    set(item, "not_on_volume", "not a file on this volume; it may be in its library cache");
}

// lstat of root/rel reached through real folders only: no link below root is followed.
bool statBelow(const QString &root, const QString &rel, struct stat *st) {
    const QStringList parts = rel.split('/');
    QString path = root;
    for (int i = 0; i < parts.size(); ++i) {
        path += '/' + parts[i];
        if (::lstat(QFile::encodeName(path).constData(), st) != 0 || (i + 1 < parts.size() && !S_ISDIR(st->st_mode))) return false;
    }
    return true;
}

// Whether the prefix's entry is as the runtime has it: the same content for a file, the same link text for a link.
bool sameAsRuntime(const QString &prefix, const QString &tree, const QString &rel) {
    struct stat mine, theirs;
    if (!statBelow(prefix, rel, &mine) || !statBelow(tree, rel, &theirs)) return false;
    if (S_ISLNK(mine.st_mode) && S_ISLNK(theirs.st_mode)) {
        const QByteArray text = FrameworkResources::linkText(prefix + '/' + rel);
        return !text.isEmpty() && text == FrameworkResources::linkText(tree + '/' + rel);
    }
    if (!S_ISREG(mine.st_mode) || !S_ISREG(theirs.st_mode) || mine.st_size != theirs.st_size) return false;
    qint64 size = 0;
    QString why;
    SafeFs::Fd file(SafeFs::openRead(tree, rel, &size, &why));
    return file.fd >= 0 && FrameworkResources::sameContent(file.fd, prefix, rel);
}

// What a plan that has had the runtime's own files taken out leaves to do. A doubt is never "present".
void planStatus(const Plan &plan, const Request &r, Item *item) {
    QStringList differing;
    for (const QString &rel : plan.conflicts) // the runtime's own, as in a prefix copied from it, is no conflict
        if (!sameAsRuntime(r.prefix, r.runtimeTree, rel)) differing << '/' + rel;
    if (!differing.isEmpty())
        return set(item, "conflict", "the prefix has something else at " + differing.mid(0, 3).join(", "));
    const QString refused = plan.refused.isEmpty() ? QString() : "not copied from the volume: " + plan.refused.mid(0, 3).join("; ");
    if (plan.files + plan.symlinks > 0)
        return set(item, "available", "on the macOS volume, missing from the prefix" + (refused.isEmpty() ? refused : "; " + refused));
    if (!refused.isEmpty()) return set(item, "conflict", refused);
    if (!plan.identical.isEmpty()) return set(item, "present", "already in the prefix");
    if (!plan.runtimeProvided.isEmpty() || !plan.shadowing.isEmpty()) return set(item, "runtime", "Darling ships these files itself");
    set(item, "not_on_volume", "the macOS volume has nothing to copy for " + item->guestPath);
}

void frameworkStatus(const Request &r, bool volume, const QString &name, Item *item) {
    bool shipped = false;
    QString found;
    for (const char *folder : {"System/Library/Frameworks/", "System/Library/PrivateFrameworks/"}) {
        const QString rel = folder + name + ".framework";
        shipped = shipped || shipsInAnyCase(r.runtimeTree, rel + "/Resources");
        if (volume && found.isEmpty() && QFileInfo(r.volume + '/' + rel).isDir() && onVolume(r.volume, rel)) found = rel;
    }
    if (!volume) {
        if (shipped) return set(item, "runtime", "Darling ships this framework's resources");
        return set(item, "volume_unavailable", "volume unavailable");
    }
    if (found.isEmpty()) return set(item, "not_on_volume", "not on this macOS volume: " + name + ".framework");
    item->guestPath = '/' + found;
    Plan plan;
    QString error;
    if (!FrameworkResources::buildPlan(r.volume, r.prefix, &plan, &error, {}, {name})) return set(item, "check_failed", error);
    FrameworkResources::excludeRuntime(&plan, r.runtimeTree);
    planStatus(plan, r, item);
}

void dataStatus(const Request &r, bool volume, const SystemResources::Resource &resource, Item *item) {
    const QString rel = resource.source;
    item->guestPath = '/' + rel;
    if (volume && QFileInfo::exists(r.volume + '/' + rel) && onVolume(r.volume, rel)) {
        Plan plan;
        QString error;
        if (!SystemResources::buildPlan(r.volume, r.prefix, &plan, &error, {}, {resource})) return set(item, "check_failed", error);
        FrameworkResources::excludeRuntime(&plan, r.runtimeTree);
        return planStatus(plan, r, item);
    }
    if (LauncherCore::runtimeShips(r.runtimeTree, resource.destination)) return set(item, "runtime", "Darling ships this itself");
    // A copy in the prefix cannot be compared with anything, so it does not count as present.
    const QFileInfo copy(r.prefix + '/' + resource.destination);
    const QString unchecked = copy.exists() || copy.isSymLink() ? QString("; what the prefix has there was not checked") : QString();
    if (!volume) return set(item, "volume_unavailable", "volume unavailable" + unchecked);
    set(item, "not_on_volume", "not on this macOS volume: " + item->guestPath + unchecked);
}

// Which of two reports of one library says more; a reason other than "not found" must not be lost.
int weight(const Finding &f) { return f.wrongArch ? 3 : f.reason.isEmpty() ? 0 : f.reason.startsWith("image not found") ? 1 : 2; }
}

QString volumeLibrary(const QString &volume, const QString &installName) {
    const QString root = QFileInfo(volume).canonicalFilePath(), file = QFileInfo(volume + installName).canonicalFilePath();
    if (root.isEmpty() || file.isEmpty() || !within(file, root) || !QFileInfo(file).isFile()) return {};
    const QString rel = file.mid(root.size() + 1);
    return Libraries::validInstallName('/' + rel, nullptr) ? rel : QString();
}

bool Report::satisfied() const {
    for (const Item &item : items)
        if (item.status != "present") return false;
    return !logTruncated && !itemsTruncated;
}

bool check(const Request &request, Report *report, QString *code, QString *error) {
    *report = {};
    const auto failed = [&](const char *what, const QString &message) {
        *code = what;
        *error = printable(message);
        return false;
    };
    Request r = request;
    if (!QFileInfo(r.prefix).isDir()) return failed("bad-prefix", "Select an existing prefix directory: " + r.prefix);
    if (LauncherCore::bundleExecutable(QDir(r.prefix).filePath(r.app)).isEmpty())
        return failed("missing-binary", "The app has no executable named by its Info.plist: " + r.app);
    if (r.runtimeTree.isEmpty()) return failed("no-runtime", "Cannot tell which Darling runtime this prefix runs on; pass --runtime-root DIR.");
    QString text, why;
    if (!r.log.isEmpty() && !readLog(r.log, &text, &report->logTruncated, &why)) return failed("unreadable-log", why);
    report->volumeAvailable = !r.volume.isEmpty() && LauncherCore::looksLikeMacVolume(r.volume);
    if (report->volumeAvailable && !LauncherCore::validateLocations(r.volume, r.prefix, &why)) return failed("check-failed", why);

    QList<Finding> unique;
    QHash<QString, int> seen;
    for (const Finding &f : r.earlier + parseLog(text)) {
        const QString key = QString::number(f.kind) + f.name;
        const auto it = seen.constFind(key);
        if (it != seen.cend()) {
            if (weight(f) > weight(unique[*it])) unique[*it] = f;
        } else if (unique.size() < kMaxFindings) {
            seen.insert(key, int(unique.size()));
            unique << f;
        } else report->itemsTruncated = true;
    }
    CacheNames cache;
    QList<std::pair<int, Item>> ranked;
    for (const Finding &f : unique) {
        Item item;
        item.name = f.name;
        item.evidence = f.evidence;
        if (f.kind == Finding::Library) {
            item.kind = "library";
            libraryStatus(r, report->volumeAvailable, f, &cache, &item);
        } else if (f.kind == Finding::Framework) {
            item.kind = "framework-resources";
            frameworkStatus(r, report->volumeAvailable, f.name, &item);
        } else {
            item.kind = "data";
            for (const KnownNeed &need : knownNeeds())
                if (need.resource.name == f.name) dataStatus(r, report->volumeAvailable, need.resource, &item);
        }
        for (QString *field : {&item.name, &item.guestPath, &item.evidence, &item.detail}) *field = printable(*field);
        const bool asked = std::any_of(r.earlier.cbegin(), r.earlier.cend(), [&](const Finding &e) { return e.kind == f.kind && e.name == f.name; });
        ranked << std::pair<int, Item>(item.status == "present" ? 3 : item.status != "available" ? 2 : asked ? 0 : 1, item);
    }
    // A log full of made up names must not push out what can really be imported.
    if (ranked.size() > kMaxItems) {
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        report->itemsTruncated = true;
    }
    for (int i = 0; i < ranked.size() && i < kMaxItems; ++i) report->items << ranked[i].second;
    return true;
}
}
