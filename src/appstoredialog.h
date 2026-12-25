// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "storeaccountbar.h"
#include "storesession.h"
#include <QDialog>

class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;

// The App Store window. Every text of the store and of the tool is shown as plain text.
class AppStoreDialog : public QDialog {
    Q_OBJECT
public:
    // Calls go() once the prefix may be written, or refused(why). Either may come later, or never.
    using Gate = std::function<void(std::function<void()> go, std::function<void(const QString &)> refused)>;
    AppStoreDialog(const StoreOptions &options, const Gate &gate, QWidget *parent = nullptr);
    bool mayClose(); // asks to cancel what runs; true when nothing runs any more
    void reject() override;

signals:
    void installing(bool running); // from the moment the gate lets an install through until it ended

private:
    bool busy() const { return preparing || session.busy(); }
    void search();
    void refresh();
    void confirmInstall();
    void start(const StoreSearch::App &app, bool acquire);
    void cancel();
    const StoreSearch::App *selected() const;

    StoreSession session;
    StoreSearch::Client client;
    Gate gate;
    QList<StoreSearch::App> results;
    QString searched; // the country of the results
    bool preparing = false, closeWhenDone = false, asking = false;
    int ends = 0; // counts the moments nothing ran, to tell what was asked about from what started later
    int generation = 0; // a cancel while preparing drops the gate's answer
    StoreAccountBar *accountBar;
    QLabel *reason, *status;
    QPushButton *searchButton, *installButton, *cancelButton;
    QLineEdit *term, *country;
    QComboBox *platform;
    QTreeWidget *table;
    QProgressBar *bar;
};
