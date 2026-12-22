// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QMap>
#include <QString>

// The source a nightly was built from: <data>/component-trees/<nightly id>/component-tree.json, holding
// {"commit": superproject commit, "repos": {"owner/name": {"path": checkout inside the tree, "sha": commit}}}.
namespace ComponentTree {
struct Tree {
    QString nightly, commit, problem; // problem says why there is no usable tree
    QMap<QString, QString> repos;     // repository -> the commit the nightly pins
    QString folder;                   // holds source/ and build/
    // The commit a fix of repo must start from; empty when the result cannot be verified, with the reason in why.
    QString base(const QString &repo, QString *why) const;
};
// The tree for the nightly behind a Darling launcher. A run in the guest could have written it, so it is checked.
Tree read(const QString &launcher);
}
