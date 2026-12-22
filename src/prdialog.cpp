// SPDX-License-Identifier: GPL-3.0-or-later
#include "prdialog.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QtConcurrent>

namespace {
// The signed-in GitHub account; empty with the reason in error.
QString account(QString *error) {
    QProcess gh;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove("GH_HOST"); env.remove("GH_REPO"); // as PrSubmission: always github.com
    gh.setProcessEnvironment(env);
    gh.start("gh", {"api", "user", "--jq", ".login"});
    if (!gh.waitForFinished(30000) || gh.exitStatus() != QProcess::NormalExit || gh.exitCode() != 0) {
        const QString said = QString::fromUtf8(gh.readAllStandardError()).trimmed();
        *error = "Cannot read your GitHub account: " + (said.isEmpty() ? gh.errorString() : said);
        gh.kill();
        gh.waitForFinished(5000);
        return {};
    }
    return QString::fromUtf8(gh.readAllStandardOutput()).trimmed();
}
// The agent's text without characters that only change how the rest looks.
QString plain(const QString &text) {
    QString result;
    for (const char32_t c : text.toStdU32String())
        if (const auto category = QChar::category(c); c == '\n' || c == '\t' || (category != QChar::Other_Control && category != QChar::Other_Format)) result += QString::fromUcs4(&c, 1);
    return result;
}
QString existing(const QStringList &terms) {
    const PrSearch::Result result = terms.isEmpty() ? PrSearch::Result{} : PrSearch::search({}, terms);
    QString text = result.summary();
    for (const PrSearch::Found &found : result.found)
        text += "\n  " + QString(found.isPr ? "PR " : "Issue ") + found.repo + '#' + QString::number(found.number) + " (" + found.state + "): " + found.title.simplified() + "\n    " + found.url;
    return PrSubmission::visible(text);
}
}
DraftPrDialog::DraftPrDialog(const PrSubmission::Request &value, const QStringList &searchTerms, QWidget *parent, const QString &target, const QString &fork)
    : QDialog(parent), request(value), terms(searchTerms), targetUrl(target), forkUrl(fork) {
    setObjectName("draftPrDialog"); setWindowTitle("Draft PR for a verified fix"); setAttribute(Qt::WA_DeleteOnClose); resize(900, 760);
    auto *layout = new QVBoxLayout(this);
    const auto label = [layout](const QString &text) { auto *l = new QLabel(text); l->setWordWrap(true); l->setTextFormat(Qt::PlainText); layout->addWidget(l); return l; };
    label("The agent wrote this title and description. Correct them: they are published under your name. The result of the verification is put above the description.");
    title = new QLineEdit(plain(request.title).simplified()); title->setObjectName("draftPrTitle"); layout->addWidget(title);
    body = new QTextEdit; body->setObjectName("draftPrBody"); body->setAcceptRichText(false); body->setPlainText(plain(request.body)); layout->addWidget(body, 1);
    prepareButton = new QPushButton("Prepare and show what would be sent"); prepareButton->setObjectName("prepareDraftPr"); layout->addWidget(prepareButton);
    review = new QTextEdit; review->setObjectName("draftPrReview"); review->setReadOnly(true); layout->addWidget(review, 3);
    status = label("Nothing was sent. Preparing reads from GitHub and searches existing issues and PRs; it pushes nothing."); status->setObjectName("draftPrStatus");
    auto *buttons = new QHBoxLayout; layout->addLayout(buttons);
    submitButton = new QPushButton("Push to my fork and open the draft PR"); submitButton->setObjectName("submitDraftPr"); submitButton->setEnabled(false); buttons->addWidget(submitButton);
    closeButton = new QPushButton("Close"); buttons->addWidget(closeButton);
    for (auto *button : {prepareButton, submitButton, closeButton}) button->setAutoDefault(false); // Return in the title sends nothing
    connect(prepareButton, &QPushButton::clicked, this, &DraftPrDialog::prepare);
    connect(submitButton, &QPushButton::clicked, this, &DraftPrDialog::submit);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::reject);
    connect(title, &QLineEdit::textChanged, this, &DraftPrDialog::discard);
    connect(body, &QTextEdit::textChanged, this, &DraftPrDialog::discard);
    connect(&preparing, &QFutureWatcher<Prepared>::finished, this, [this] { prepared(preparing.result()); });
    connect(&submitting, &QFutureWatcher<PrSubmission::Outcome>::finished, this, [this] { submitted(submitting.result()); });
}
DraftPrDialog::~DraftPrDialog() {
    preparing.disconnect(this); submitting.disconnect(this);
    preparing.waitForFinished(); submitting.waitForFinished();
}
void DraftPrDialog::reject() { if (!busy) QDialog::reject(); }
void DraftPrDialog::setBusy(bool value, const QString &message) {
    busy = value;
    title->setReadOnly(busy); body->setReadOnly(busy);
    prepareButton->setEnabled(!busy); closeButton->setEnabled(!busy); submitButton->setEnabled(!busy && ready);
    status->setText(PrSubmission::visible(message));
}
void DraftPrDialog::discard() {
    if (!ready) return;
    ready.reset(); review->clear();
    setBusy(false, "The text changed. Prepare it again to see what would be sent.");
}
void DraftPrDialog::prepare() {
    ready.reset(); review->clear();
    setBusy(true, "Preparing the commit and searching existing issues and PRs…");
    PrSubmission::Request wanted = request;
    wanted.title = title->text().trimmed(); wanted.body = body->toPlainText();
    preparing.setFuture(QtConcurrent::run([wanted, terms = terms, target = targetUrl, fork = forkUrl]() mutable {
        Prepared result;
        const QString login = account(&result.error);
        if (login.isEmpty()) return result;
        wanted.head = login + ':' + wanted.head;
        result.existing = existing(terms);
        result.submission = std::make_shared<PrSubmission>(wanted, target, fork);
        if (!result.submission->prepare()) result.error = result.submission->error();
        return result;
    }));
}
void DraftPrDialog::prepared(const Prepared &result) {
    if (!result.error.isEmpty()) return setBusy(false, result.error + " Nothing was sent.");
    ready = result.submission;
    review->setPlainText(result.existing + "\n\n" + ready->review());
    setBusy(false, "Nothing was sent yet. Read everything above: the second button publishes exactly this.");
}
void DraftPrDialog::submit() {
    if (!ready || busy) return;
    setBusy(true, "Pushing the branch and opening the draft PR…");
    submitting.setFuture(QtConcurrent::run([submission = ready] { return submission->submit(submission->commit(), submission->tree()); }));
}
void DraftPrDialog::submitted(const PrSubmission::Outcome &outcome) {
    // Once there is a PR, another click must not send anything again.
    if (!outcome.url.isEmpty()) ready.reset();
    setBusy(false, outcome.message());
    if (!outcome.url.isEmpty()) prepareButton->setEnabled(false);
}
