// SPDX-License-Identifier: GPL-3.0-or-later
#include "fixverifypanel.h"
#include "log.h"
#include "prsubmit.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTextEdit>
#include <QThread>
#include <QVBoxLayout>
#include <QtConcurrent>

FixVerifyPanel::FixVerifyPanel(const FixVerify::Options &value, const QString &off, QWidget *parent) : QWidget(parent), options(value) {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins({});
    status = new QLabel(off.isEmpty()
        ? "Not verified. Verifying starts the app in " + PrSubmission::visible(options.prefix) + " as it is, builds the library without and with the patch, "
          "and starts the app " + QString::number(2 * FixVerdict::kRuns) + " more times to compare. Nothing is installed. Close Darling apps of this prefix first."
        : "This patch cannot be verified: " + PrSubmission::visible(off));
    status->setObjectName("fixVerifyStatus"); status->setWordWrap(true); status->setTextFormat(Qt::PlainText); layout->addWidget(status);
    details = new QTextEdit; details->setObjectName("fixVerifyRuns"); details->setReadOnly(true); details->setMaximumHeight(160); details->hide(); layout->addWidget(details);
    auto *buttons = new QHBoxLayout; layout->addLayout(buttons);
    startButton = new QPushButton("Verify in this prefix"); startButton->setObjectName("startFixVerify"); startButton->setEnabled(off.isEmpty()); buttons->addWidget(startButton);
    stopButton = new QPushButton("Stop"); stopButton->setObjectName("stopFixVerify"); stopButton->setEnabled(false); buttons->addWidget(stopButton);
    connect(startButton, &QPushButton::clicked, this, &FixVerifyPanel::start);
    connect(stopButton, &QPushButton::clicked, this, &FixVerifyPanel::stop);
    connect(&watcher, &QFutureWatcher<FixVerify::Result>::finished, this, [this] { done(watcher.result()); });
}
FixVerifyPanel::~FixVerifyPanel() {
    if (!running) return;
    control->cancel = true;
    watcher.disconnect(this);
    watcher.waitForFinished();
}
void FixVerifyPanel::setRunning(bool value) {
    running = value;
    startButton->setEnabled(!running); stopButton->setEnabled(running);
    emit runningChanged(running);
}
void FixVerifyPanel::start() {
    if (const QString why = refusal ? refusal() : QString(); !why.isEmpty()) {
        status->setText("Not verified: " + PrSubmission::visible(why));
        return;
    }
    control = std::make_shared<Control>();
    details->hide();
    setRunning(true);
    status->setText("Checking the prefix…");
    FixVerify::Hooks hooks;
    // They are called on the verifying thread, which the destructor waits for.
    hooks.progress = [this](const QString &message) {
        QMetaObject::invokeMethod(this, [this, message] { if (running && !control->cancel) status->setText(PrSubmission::visible(message)); }, Qt::QueuedConnection);
    };
    hooks.cancelled = [control = control] { return control->cancel.load(); };
    hooks.consent = [this, control = control] {
        QMetaObject::invokeMethod(this, &FixVerifyPanel::ask, Qt::QueuedConnection);
        while (control->answer == Open && !control->cancel) QThread::msleep(50);
        return control->answer == Yes;
    };
    watcher.setFuture(QtConcurrent::run([options = options, hooks] { return FixVerify::verify(options, hooks); }));
}
void FixVerifyPanel::stop() {
    control->cancel = true;
    stopButton->setEnabled(false);
    status->setText("Stopping: the app and its prefix are being shut down…");
}
void FixVerifyPanel::ask() {
    if (!running || control->cancel) return;
    auto *box = new QMessageBox(QMessageBox::Warning, "Run the patched library?",
        "The library is built. The app now starts " + QString::number(2 * FixVerdict::kRuns) + " times in " + PrSubmission::visible(options.prefix)
        + ", every second time with the code the agent wrote.\n\nThat code runs with your rights: it can read, change and delete your files and use the network. "
          "Read the patch before you agree.", QMessageBox::NoButton, this);
    box->setObjectName("fixVerifyConsent"); box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose);
    auto *yes = box->addButton("Run the patched library", QMessageBox::AcceptRole); yes->setObjectName("acceptFixVerify");
    auto *no = box->addButton("Do not run it", QMessageBox::RejectRole); no->setObjectName("declineFixVerify");
    box->setDefaultButton(no); box->setEscapeButton(no);
    connect(box, &QMessageBox::finished, this, [box, yes, control = control] { control->answer = box->clickedButton() == yes ? Yes : No; });
    box->open();
}
void FixVerifyPanel::done(const FixVerify::Result &result) {
    QString said = result.verified
        ? "Verified: without the patch the app failed as reported every time, with it that failure never came back and the app exited normally or was still running when the time was up."
        : result.cancelled ? QString("Not verified: you stopped the verification.") : "Not verified: " + PrSubmission::visible(result.reason.section('\n', 0, 0));
    if (!result.leftover.isEmpty()) said += ' ' + PrSubmission::visible(result.leftover);
    QStringList runs;
    for (const FixVerify::Run &run : result.runs)
        runs << run.name + " (" + QString::number(run.seconds, 'f', 1) + " s): " + PrSubmission::visible(run.result.detail);
    // It may quote a compiler and with it the agent's source, so only its first line stands next to the launcher's words.
    if (result.reason.contains('\n')) runs << "Output:\n" + PrSubmission::visible(result.reason);
    details->setPlainText(runs.join('\n') + (result.record.isEmpty() ? QString() : "\nRecord: " + result.record));
    details->setVisible(!result.record.isEmpty());
    status->setText(said);
    LauncherLog::writeChecked("agent", said);
    setRunning(false);
    emit judged(result.verified);
}
