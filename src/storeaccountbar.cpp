// SPDX-License-Identifier: GPL-3.0-or-later
#include "storeaccountbar.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>

void storeQuestion(QWidget *parent, const QString &name, const QString &title, const QString &text, const std::function<void()> &yes) {
    auto *box = new QMessageBox(QMessageBox::Question, title, text, QMessageBox::Yes | QMessageBox::No, parent);
    box->setObjectName(name);
    box->setTextFormat(Qt::PlainText);
    box->setDefaultButton(QMessageBox::No);
    box->setAttribute(Qt::WA_DeleteOnClose);
    QObject::connect(box, &QDialog::finished, parent, [box, yes] {
        if (box->clickedButton() == box->button(QMessageBox::Yes)) yes();
    });
    box->open();
}

StoreAccountBar::StoreAccountBar(StoreAccount *account, QWidget *parent) : QWidget(parent), account(account) {
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    line = new QLabel;
    line->setObjectName("storeAccount");
    line->setTextFormat(Qt::PlainText); // it holds what the tool said
    line->setWordWrap(true);
    layout->addWidget(line, 1);
    const auto button = [this, layout](const char *name, const QString &text, const std::function<void()> &clicked) {
        auto *b = new QPushButton(text);
        b->setObjectName(name);
        b->setAutoDefault(false); // Enter in a field must not press a button
        connect(b, &QPushButton::clicked, this, clicked);
        layout->addWidget(b);
        return b;
    };
    fetch = button("storeFetch", "&Fetch ipatool", [account] { account->fetchTool(); });
    signInButton = button("storeSignIn", "Sign &in", [this] { signIn(); });
    checkAgain = button("storeCheck", "Check &again", [this] {
        terminalAsked = false;
        this->account->check();
    });
    connect(account, &StoreAccount::changed, this, &StoreAccountBar::refresh);
    refresh();
}

void StoreAccountBar::setBlocked(bool on) {
    blocked = on;
    refresh();
}

void StoreAccountBar::refresh() {
    using State = StoreAccount::State;
    const State state = account->state();
    QString text = state == State::ToolMissing ? "ipatool, which signs in and downloads, is not installed or cannot be started."
                   : state == State::NoKeyring ? "No desktop keyring."
                   : state == State::NotSignedIn ? "Not signed in."
                   : state == State::Error ? "ipatool reported an error."
                   : state == State::SignedIn ? "Signed in as " + account->email() + "."
                   : account->busy() ? "Checking the account…" : "The account has not been checked.";
    if (!account->message().isEmpty()) text += ' ' + account->message();
    else if (terminalAsked) text += " Sign in in the terminal that opens, then choose Check again.";
    if (state == State::SignedIn && !account->busy() && !account->ownedListComplete()) {
        const QStringList missing = account->incompleteLists();
        // iPhone and iPad apps share a licence, so either of their lists stops both.
        const bool mac = missing.contains("Mac"), ios = missing.size() > int(mac);
        const QString list = mac && ios ? "" : mac ? "Mac " : "iPhone and iPad ";
        const QString app = mac && ios ? "" : mac ? "Mac " : "iPhone or iPad ";
        text += QString(" The list of your %1apps is incomplete, so no new %2app can be got. Choose Check again.").arg(list, app);
    }
    line->setText(text);
    fetch->setVisible(state == State::ToolMissing);
    // Also after an unnamed error: ipatool prints Apple's own text, so a sign-in that ran out looks like one.
    signInButton->setVisible(state == State::NotSignedIn || state == State::Error || state == State::NoKeyring);
    for (QPushButton *b : {fetch, signInButton, checkAgain}) b->setEnabled(!blocked && !account->busy());
}

void StoreAccountBar::signIn() {
    const auto open = [this] {
        QSettings("cristim", "darling-launcher").setValue("appStore/signInNoticeSeen", true);
        terminalAsked = true;
        account->signIn();
    };
    if (QSettings("cristim", "darling-launcher").value("appStore/signInNoticeSeen").toBool()) return open();
    storeQuestion(this, "storeNotice", "Signing in to the App Store",
                  "Sign-in is done by ipatool, a separate program, in a terminal window. You type your Apple ID, password and code "
                  "there; the launcher never sees them.\n\nipatool runs Apple components in an emulator and presents itself to "
                  "Apple as a Mac, which may put your account at risk. It keeps your password in the desktop keyring.\n\n"
                  "Open the terminal?",
                  open);
}
