// SPDX-License-Identifier: GPL-3.0-or-later
#include "componenttree.h"
#include "discovery.h"
#include "nightlyruntime.h"
#include "safefs.h"
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace {
constexpr qint64 MaxFile = 1 << 20;
const QString Superproject = QStringLiteral("darlinghq/darling");
// A JSON object in folder/relPath, reached and read without following a link; empty when it cannot be taken.
QJsonObject object(const QString &folder, const QString &relPath) {
    QByteArray data; bool exists = false; QString error;
    if (!SafeFs::readFile(folder, relPath, MaxFile, &data, &exists, &error, true)) return {};
    return QJsonDocument::fromJson(data).object();
}
bool commitId(const QJsonValue &value) {
    static const QRegularExpression id("\\A[0-9a-f]{40}\\z");
    return value.isString() && id.match(value.toString()).hasMatch();
}
// A directory below tree. Only such a path, with no "..", link or doubled slash, is its own canonical spelling.
bool inside(const QString &tree, const QString &path) {
    const QFileInfo found(tree + '/' + path);
    return path == "." || (found.isDir() && found.canonicalFilePath() == QFileInfo(tree).canonicalFilePath() + '/' + path);
}
}

ComponentTree::Tree ComponentTree::read(const QString &launcher) {
    Tree tree;
    const auto unusable = [&tree](const QString &why) { Tree t; t.nightly = tree.nightly; t.problem = why; return t; };
    tree.nightly = NightlyRuntime::id(launcher);
    if (tree.nightly.isEmpty()) return unusable("the app does not run on an installed darlinghq nightly.");
    if (const QString broken = NightlyRuntime::error(launcher); !broken.isEmpty()) return unusable(broken);
    const QString data = LauncherDiscovery::dataRoot(), folder = data + "/component-trees", file = tree.nightly + "/component-tree.json";
    // The receipt records the short commit the nightly's name ends in.
    const QString built = object(data + "/runtimes", tree.nightly + "/nightly-receipt.json").value("commit").toString();
    if (built != tree.nightly.section('-', 2)) return unusable("the receipt of " + tree.nightly + " does not name the commit it was built from.");
    if (!QFileInfo::exists(folder + '/' + file)) return unusable("there is no component tree for " + tree.nightly + " (" + folder + '/' + file + " is missing).");
    const QString damaged = "the component tree " + folder + '/' + tree.nightly + " is not usable: ";
    const QJsonObject json = object(folder, file);
    const QJsonValue commit = json.value("commit"), repos = json.value("repos");
    if (!commitId(commit) || !repos.isObject()) return unusable(damaged + "component-tree.json cannot be read.");
    tree.commit = commit.toString();
    if (!tree.commit.startsWith(built)) return unusable(damaged + "it was made from " + tree.commit + ", the nightly from " + built + '.');
    for (const char *part : {"source", "build"}) // both are built from later
        if (!inside(folder + '/' + tree.nightly, part)) return unusable(damaged + part + " is not a folder in it.");
    static const QRegularExpression name("\\A[A-Za-z0-9_-][A-Za-z0-9_.-]*/[A-Za-z0-9_-][A-Za-z0-9_.-]*\\z");
    const QJsonObject entries = repos.toObject();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const QJsonObject entry = it.value().toObject();
        const QJsonValue path = entry.value("path"), sha = entry.value("sha");
        if (!name.match(it.key()).hasMatch() || !commitId(sha) || !path.isString() || !inside(folder + '/' + tree.nightly, path.toString())
            || (it.key() == Superproject && sha.toString() != tree.commit))
            return unusable(damaged + "an entry of component-tree.json is wrong.");
        tree.repos.insert(it.key(), sha.toString());
    }
    tree.folder = folder + '/' + tree.nightly;
    return tree;
}

QString ComponentTree::Tree::base(const QString &repo, QString *why) const {
    const QString sha = !problem.isEmpty() ? QString() : repo == Superproject ? commit : repos.value(repo);
    *why = !sha.isEmpty() ? QString() : !problem.isEmpty() ? problem : "the component tree of " + nightly + " does not hold " + repo + '.';
    return sha;
}
