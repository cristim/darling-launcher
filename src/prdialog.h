// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "prsearch.h"
#include "prsubmit.h"
#include <QDialog>
#include <QFutureWatcher>
#include <memory>

class QLabel;
class QLineEdit;
class QPushButton;
class QTextEdit;
// Turns one verified patch into a draft PR in two steps: prepare and show everything that would be sent, then, on a
// second click, push it to the user's own fork and open the draft. Nothing is pushed before that click.
class DraftPrDialog : public QDialog {
    Q_OBJECT
public:
    // request.head holds only the branch; its owner is the signed-in GitHub account. The URLs exist for tests.
    DraftPrDialog(const PrSubmission::Request &request, const QStringList &searchTerms, QWidget *parent = nullptr,
                  const QString &targetUrl = {}, const QString &forkUrl = {});
    ~DraftPrDialog() override;
    bool isBusy() const { return busy; }
    void reject() override;
private:
    struct Prepared { std::shared_ptr<PrSubmission> submission; QString error, existing; };
    void prepare();
    void prepared(const Prepared &result);
    void submit();
    void submitted(const PrSubmission::Outcome &outcome);
    // What was shown no longer matches the fields: it has to be prepared again.
    void discard();
    void setBusy(bool value, const QString &message);
    PrSubmission::Request request;
    QStringList terms;
    QString targetUrl, forkUrl;
    std::shared_ptr<PrSubmission> ready; // what the review shows; null when nothing may be sent
    QFutureWatcher<Prepared> preparing;
    QFutureWatcher<PrSubmission::Outcome> submitting;
    QLineEdit *title;
    QTextEdit *body, *review;
    QLabel *status;
    QPushButton *prepareButton, *submitButton, *closeButton;
    bool busy = false;
};
