// SPDX-License-Identifier: GPL-3.0-or-later
#include "prsearch.h"
#include "prsubmit.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>

namespace {
constexpr int MaxTerms = 6, TimeoutMs = 30 * 1000;
}
QString PrSearch::Result::summary() const {
    if (!error.isEmpty()) return "The search for existing issues and PRs failed (" + error + "). This does not mean there are none.";
    if (searched.isEmpty()) return "Existing issues and PRs were not searched: no file or symbol is known.";
    return (found.isEmpty() ? "No existing issue or PR found for " : QString::number(found.size()) + " existing issue(s) or PR(s) mention ") + searched.join(", ") + ".";
}
QStringList PrSearch::terms(const QString &symbol, const QStringList &files) {
    static const QRegularExpression safe("^[A-Za-z0-9_$.+][A-Za-z0-9_$.+ -]{2,120}$");
    QStringList candidates{QString(symbol).replace(QRegularExpression("[\\[\\]:]+"), " ").remove(QRegularExpression("^[-+]+")).simplified()}, result;
    for (const QString &file : files) candidates << file.section('/', -1);
    for (const QString &term : candidates)
        if (result.size() < MaxTerms && safe.match(term).hasMatch() && PrSubmission::personalData(term).isEmpty() && !result.contains(term)) result << term;
    return result;
}
PrSearch::Result PrSearch::search(const QString &repo, const QStringList &terms) {
    Result result; result.searched = terms;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove("GH_HOST"); env.remove("GH_REPO");
    QStringList urls;
    for (const QString &term : terms) {
        QProcess gh; gh.setProcessEnvironment(env);
        const QStringList scope = repo.isEmpty() ? QStringList{"--owner", "darlinghq"} : QStringList{"--repo", repo};
        gh.start("gh", QStringList{"search", "issues", "--include-prs"} + scope + QStringList{"--limit", "20", "--json", "number,title,state,url,repository,isPullRequest", "--", term});
        gh.closeWriteChannel();
        if (!gh.waitForFinished(TimeoutMs) || gh.exitStatus() != QProcess::NormalExit || gh.exitCode() != 0) {
            gh.kill(); gh.waitForFinished(1000);
            result.error = "GitHub CLI could not search"; return result;
        }
        const QJsonDocument answer = QJsonDocument::fromJson(gh.readAllStandardOutput());
        if (!answer.isArray()) { result.error = "unreadable search answer"; return result; }
        for (const auto &value : answer.array()) {
            const QJsonObject item = value.toObject();
            const QString url = item.value("url").toString();
            // The URL is opened in a browser, so only a GitHub one is accepted.
            if (!url.startsWith("https://github.com/") || item.value("number").toInt() <= 0) { result.error = "unreadable search answer"; return result; }
            if (urls.contains(url)) continue;
            urls << url;
            result.found << Found{item.value("number").toInt(), item.value("repository").toObject().value("nameWithOwner").toString(),
                                  item.value("title").toString(), item.value("state").toString(), url,
                                  item.value("isPullRequest").toBool()};
        }
    }
    return result;
}
