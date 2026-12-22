// SPDX-License-Identifier: GPL-3.0-or-later
#include "appneeds.h"
#include <QRegularExpression>

namespace AppNeeds {
namespace {
const char *const kLangidAssertion =
    "Assertion failed: (stat(path, &stat_data) == 0), function _open_and_mmap_for_reading, file LanguageIdentifier.c";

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
        if (line.contains(kLangidAssertion)) found << Finding{Finding::Data, "langid", {}, {}, false, line.trimmed()};
    }
    return found;
}
}
