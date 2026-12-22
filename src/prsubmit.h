// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "agentharvest.h"
#include <QString>
#include <QLockFile>
#include <QStringList>
#include <QTemporaryDir>
#include <memory>

// Publishes one patch as a draft PR. The commit is built in a private clone made after the agent finished, so
// nothing but the patch text comes from the agent's repository. The calls block: run them off the GUI thread.
class PrSubmission {
public:
    // What a run of the fix measured: the tree that was built and run, and the sentences the PR body gets.
    struct Verified { QString tree, summary; };
    // repo is darlinghq/<repo>, head is owner:branch. change is the harvest of the agent's work and base the commit
    // it was made against, which becomes the parent. change.tree, verified.tree and the committed tree must agree.
    struct Request { QString repo, head, title, body; AgentHarvest::Result change; QString base; Verified verified; };
    struct Outcome {
        QString url, error;
        QString message() const { return error.isEmpty() ? "Draft PR submitted: " + url : url.isEmpty() ? error : error + " PR: " + url; }
    };
    // The URLs exist for tests; empty means github.com.
    explicit PrSubmission(const Request &request, const QString &targetUrl = {}, const QString &forkUrl = {});
    bool prepare();
    QString error() const { return failure; }
    QString commit() const { return sha; }
    QString tree() const { return treeId; }
    QStringList files() const { return changed; }
    // Everything that will leave this machine, and what the user should know before it does. Escaped for display.
    QString review() const;
    // Names the kind of personal or secret data found in text that is about to be sent; empty when none is.
    static QString personalData(const QString &text);
    // Text for display, with control and bidirectional characters spelled out.
    static QString visible(const QString &text);
    // Removes private clones whose launcher is gone.
    static void sweep();
    // The ids the user saw; anything else is refused.
    Outcome submit(const QString &confirmedCommit, const QString &confirmedTree);
private:
    bool fail(const QString &reason) { failure = reason; return false; }
    bool run(const QString &program, const QStringList &args, QByteArray *out, int timeoutMs, bool userConfig = false, const QByteArray &input = {});
    bool git(const QStringList &args, QByteArray *out = nullptr, const QByteArray &input = {});
    bool gh(const QStringList &args, QByteArray *out);
    Outcome publish(const QString &confirmedCommit, const QString &confirmedTree);
    QString keep(const QString &branch); // leaves the clone and patch on disk and returns the folder
    Request request;
    QString targetUrl, forkUrl, gitProgram, ghProgram, failure, processError, sha, shown, prBody, baseBranch, tipSha, treeId, userName, userEmail;
    QStringList changed;
    std::unique_ptr<QTemporaryDir> work;
    std::unique_ptr<QLockFile> owner; // declared after work: released before the directory goes
};
