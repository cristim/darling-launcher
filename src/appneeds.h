// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QList>
#include <QString>

// What a Mac app was missing according to its own output. The output is untrusted: an app can print anything.
namespace AppNeeds {
struct Finding {
    enum Kind { Library, Framework, Data };
    Kind kind;
    QString name;            // install name, framework name or known-need name, as printed
    QString referencedFrom;  // Library only
    QString reason;          // Library only: dyld's "Reason:", empty when none was printed
    bool wrongArch = false;  // Library only
    QString evidence;        // the log line that matched
};
// Every match in order, repeats included. The two resource-log formats the README mentions are not read: no real sample yet.
QList<Finding> parseLog(const QString &text);
}
