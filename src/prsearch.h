// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QList>
#include <QString>
#include <QStringList>

// Looks for issues and pull requests, open or closed and by anyone, before a fix is started or anything is sent. Only a repository,
// file names and a symbol leave the machine. The call blocks: run it off the GUI thread.
namespace PrSearch {
struct Found { int number; QString repo, title, state, url; bool isPr; };
struct Result {
    QList<Found> found;
    QStringList searched;
    QString error; // non-empty: the search failed, which is not the same as finding nothing
    QString summary() const;
};
// File names (never paths) and the symbol's words; anything else, or anything that looks personal, is dropped.
QStringList terms(const QString &symbol, const QStringList &files);
// An empty repo searches every darlinghq repository.
Result search(const QString &repo, const QStringList &terms);
}
