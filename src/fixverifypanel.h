// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "fixverify.h"
#include <QFutureWatcher>
#include <QWidget>
#include <atomic>
#include <functional>
#include <memory>

class QLabel;
class QPushButton;
class QTextEdit;
// Lets the user verify one saved patch in their prefix: start, consent before the built library runs, progress, stop.
class FixVerifyPanel : public QWidget {
    Q_OBJECT
public:
    // off says why this patch cannot be verified; empty when it can.
    FixVerifyPanel(const FixVerify::Options &options, const QString &off, QWidget *parent = nullptr);
    // Stops a running verification and waits until its app is shut down.
    ~FixVerifyPanel() override;
    bool isRunning() const { return running; }
    // Asked at each start, on the GUI thread: why the app must not be started now, else empty. The panel may be old.
    std::function<QString()> refusal;
signals:
    void runningChanged(bool running);
    void judged(bool verified);
private:
    enum Answer { Open, Yes, No };
    // Shared with the thread that verifies.
    struct Control { std::atomic_bool cancel = false; std::atomic<Answer> answer = Open; };
    void start();
    void stop();
    void ask();
    void done(const FixVerify::Result &result);
    void setRunning(bool value);
    FixVerify::Options options;
    std::shared_ptr<Control> control;
    QFutureWatcher<FixVerify::Result> watcher;
    QPushButton *startButton, *stopButton;
    QLabel *status;
    QTextEdit *details;
    bool running = false;
};
