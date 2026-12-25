// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "storeaccount.h"
#include <QWidget>

class QLabel;
class QPushButton;

// A yes-or-no question with plain text and No as the default. It does not block: yes runs after a Yes.
void storeQuestion(QWidget *parent, const QString &name, const QString &title, const QString &text, const std::function<void()> &yes);

// The account line of the App Store window, with "Fetch ipatool", "Sign in" and "Check again".
class StoreAccountBar : public QWidget {
    Q_OBJECT
public:
    explicit StoreAccountBar(StoreAccount *account, QWidget *parent = nullptr);
    void setBlocked(bool on); // while something else runs that the account must not change under

private:
    void refresh();
    void signIn();

    StoreAccount *account;
    bool blocked = false, terminalAsked = false;
    QLabel *line;
    QPushButton *fetch, *signInButton, *checkAgain;
};
