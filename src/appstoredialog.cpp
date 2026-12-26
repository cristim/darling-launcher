// SPDX-License-Identifier: GPL-3.0-or-later
#include "appstoredialog.h"
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {
using Ownership = StoreAccount::Ownership;
const char *const kCannotStart = "It can be installed but not started: Darling cannot run iPhone and iPad apps yet, and App Store "
                                 "apps are normally protected by FairPlay, which the launcher does not remove.";
const char *const kMacMayNotStart = "ipatool decrypts the app's package. No App Store receipt comes with it. The app may not start in "
                                    "Darling, and apps that check for a receipt quit.";

QString priceText(const StoreSearch::App &app) {
    if (!app.price) return "Unknown";
    return app.isFree() ? QString("Free") : QString::number(*app.price, 'f', 2) + ' ' + app.currency;
}
}

AppStoreDialog::AppStoreDialog(const StoreOptions &options, const Gate &gate, QWidget *parent)
    : QDialog(parent), session(options), client(options.store), gate(gate) {
    setWindowTitle("App Store");
    setWindowModality(Qt::WindowModal);
    resize(760, 520);
    auto *layout = new QVBoxLayout(this);
    const auto label = [](const char *name) {
        auto *l = new QLabel;
        l->setObjectName(name);
        l->setTextFormat(Qt::PlainText);
        l->setWordWrap(true);
        return l;
    };
    const auto button = [this](const char *name, const QString &text, const std::function<void()> &clicked) {
        auto *b = new QPushButton(text);
        b->setObjectName(name);
        b->setAutoDefault(false); // Enter in a field must not press a button
        connect(b, &QPushButton::clicked, this, clicked);
        return b;
    };
    layout->addWidget(accountBar = new StoreAccountBar(session.account()));
    (term = new QLineEdit)->setObjectName("storeTerm");
    term->setPlaceholderText("Search the App Store");
    (platform = new QComboBox)->setObjectName("storePlatform");
    platform->addItems({"iPad", "iPhone", "Mac"});
    (country = new QLineEdit)->setObjectName("storeCountry");
    country->setMaxLength(2);
    country->setFixedWidth(40);
    const QString locale = QLocale().name().section('_', 1, 1).toLower();
    country->setText(QSettings("cristim", "darling-launcher").value("appStore/country", locale.size() == 2 ? locale : "us").toString());
    connect(country, &QLineEdit::editingFinished, this,
            [this] { QSettings("cristim", "darling-launcher").setValue("appStore/country", country->text().toLower()); });
    searchButton = button("storeSearch", "Searc&h", [this] { search(); });
    connect(term, &QLineEdit::returnPressed, this, [this] { search(); });
    auto *countryLabel = new QLabel("&Country");
    countryLabel->setBuddy(country);
    auto *searchRow = new QHBoxLayout;
    searchRow->addWidget(term, 1);
    for (QWidget *w : std::initializer_list<QWidget *>{platform, countryLabel, country, searchButton}) searchRow->addWidget(w);
    layout->addLayout(searchRow);

    (table = new QTreeWidget)->setObjectName("storeResults");
    table->setHeaderLabels({"Name", "Version", "Price", "Size", "State"});
    table->setRootIsDecorated(false);
    table->setColumnWidth(0, 300);
    connect(table, &QTreeWidget::itemSelectionChanged, this, [this] { refresh(); });
    connect(table, &QTreeWidget::itemActivated, this, [this] { confirmInstall(); });
    layout->addWidget(table, 1);
    layout->addWidget(reason = label("storeReason"));
    (bar = new QProgressBar)->setObjectName("storeProgress");
    layout->addWidget(bar);
    layout->addWidget(status = label("storeStatus"));
    installButton = button("storeInstall", "&Install", [this] { confirmInstall(); });
    cancelButton = button("storeCancel", "Cance&l", [this] { cancel(); });
    auto *close = button("storeClose", "Clos&e", [this] { reject(); });
    auto *actions = new QHBoxLayout;
    actions->addWidget(installButton);
    actions->addStretch();
    actions->addWidget(cancelButton);
    actions->addWidget(close);
    layout->addLayout(actions);

    connect(&client, &StoreSearch::Client::finished, this, [this](const QList<StoreSearch::App> &apps, const QString &error) {
        results = apps;
        for (const StoreSearch::App &app : apps)
            new QTreeWidgetItem(table, {app.name, app.version, priceText(app),
                                        app.size ? QLocale().formattedDataSize(*app.size) : QString("Unknown")});
        status->setText(!error.isEmpty() ? error : apps.isEmpty() ? QString("Nothing found. Check the store country.") : QString());
        refresh();
    });
    connect(session.account(), &StoreAccount::changed, this, [this] { refresh(); });
    connect(&session, &StoreSession::stageChanged, this, [this] {
        using Stage = StoreSession::Stage;
        const Stage stage = session.stage();
        status->setText(stage == Stage::Purchase ? "Getting the app…" : stage == Stage::Download ? "Downloading…" : "Installing…");
        bar->setRange(0, 0);
    });
    connect(&session, &StoreSession::progress, this, [this](qint64 bytes, qint64 total) {
        status->setText("Downloading… " + QLocale().formattedDataSize(bytes)
                        + (total ? " of " + QLocale().formattedDataSize(total) : QString()));
        bar->setRange(0, total ? 1000 : 0);
        if (total) bar->setValue(int(qMin(bytes, total) * 1000 / total));
    });
    connect(&session, &StoreSession::finished, this, [this](const StoreSession::Result &result) {
        status->setText(result.text());
        refresh();
        emit installing(false);
        if (closeWhenDone) QDialog::reject();
    });
    session.account()->check();
    refresh();
}

const StoreSearch::App *AppStoreDialog::selected() const {
    const int row = table->indexOfTopLevelItem(table->currentItem());
    return row >= 0 && row < results.size() ? &results[row] : nullptr;
}

void AppStoreDialog::refresh() {
    StoreAccount *account = session.account();
    const bool signedIn = account->state() == StoreAccount::State::SignedIn, idle = !busy();
    accountBar->setBlocked(preparing);
    if (idle) ++ends;
    searchButton->setEnabled(!preparing && !session.installing());
    for (int row = 0; row < results.size() && row < table->topLevelItemCount(); ++row) {
        const StoreSearch::App &app = results[row];
        const Ownership owner = account->ownership(app);
        QString text = signedIn && owner == Ownership::Owned ? QString("Owned")
                       : !app.price ? QString("Price unknown") : app.isFree() ? QString("Free") : QString("Paid");
        if (signedIn && owner == Ownership::Unknown) text += ", ownership unknown";
        if (app.kind == StoreSearch::Kind::Mac) text = "Mac app, " + text.toLower();
        table->topLevelItem(row)->setText(4, text);
    }
    const StoreSearch::App *app = selected();
    const QString why = app ? account->whyNot(*app) : QString();
    reason->setText(why);
    installButton->setVisible(app && why.isEmpty());
    installButton->setText(app && account->ownership(*app) == Ownership::Owned ? "&Install" : "&Get and install");
    installButton->setEnabled(idle);
    cancelButton->setVisible(!idle);
    bar->setVisible(!idle);
}

void AppStoreDialog::search() {
    if (preparing || session.installing()) return;
    searched = country->text().trimmed().toLower();
    QSettings("cristim", "darling-launcher").setValue("appStore/country", searched);
    client.cancel();
    results.clear();
    table->clear();
    QString error;
    const int choice = platform->currentIndex();
    const auto entity = choice == 1 ? StoreSearch::Entity::IPhoneSoftware : choice == 2 ? StoreSearch::Entity::MacSoftware
                                                                        : StoreSearch::Entity::IPadSoftware;
    status->setText(client.search(term->text(), searched, entity, &error) ? QString("Searching…") : error);
    refresh();
}

void AppStoreDialog::confirmInstall() {
    const StoreSearch::App *found = selected();
    if (!found || busy() || !session.account()->whyNot(*found).isEmpty()) return;
    const StoreSearch::App app = *found; // the results may change while the question is open
    const bool get = session.account()->ownership(app) != Ownership::Owned;
    const QString name = app.name.simplified().left(200);
    const QString text = get ? "Get “" + name + "” (" + priceText(app) + ")?\n\nThis adds the app to your Apple account, accepts "
                               "any new App Store terms, and declares the age check done."
                             : "Install “" + name + "”?";
    const char *const warning = app.kind == StoreSearch::Kind::Mac ? kMacMayNotStart : kCannotStart;
    storeQuestion(this, "storeConfirm", get ? "Get and install" : "Install", text + "\n\n" + warning, [this, app, get] { start(app, get); });
}

void AppStoreDialog::start(const StoreSearch::App &app, bool acquire) {
    if (busy()) return;
    preparing = true;
    const int run = ++generation;
    status->setText("Preparing the prefix…");
    bar->setRange(0, 0);
    refresh();
    const QPointer<AppStoreDialog> self(this);
    gate(
        [self, run, app, acquire] {
            if (!self || run != self->generation) return;
            self->preparing = false;
            emit self->installing(true);
            QString error;
            if (!self->session.install(app, self->searched, acquire, &error)) {
                self->status->setText(error);
                emit self->installing(false);
            }
            self->refresh();
        },
        [self, run](const QString &why) {
            if (!self || run != self->generation) return;
            self->preparing = false;
            self->status->setText(why);
            self->refresh();
        });
}

void AppStoreDialog::cancel() {
    if (preparing) {
        preparing = false;
        ++generation;
        status->setText("Cancelled.");
    }
    session.cancel();
    refresh();
}

bool AppStoreDialog::mayClose() {
    // While the question is open, or a Yes to it still waits for an import to end, there is nothing more to ask.
    if (closeWhenDone || asking) return false;
    if (!busy()) return true;
    QMessageBox box(QMessageBox::Question, "Cancel?", "The App Store window is still working. Cancel that?",
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setObjectName("storeCancelAsk");
    box.setDefaultButton(QMessageBox::No);
    const int before = ends;
    asking = true;
    const bool yes = box.exec() == QMessageBox::Yes;
    asking = false;
    if (!yes) return false;
    if (before != ends) return !busy(); // what was asked about is over; what started since is left alone
    cancel();
    closeWhenDone = busy(); // an import ends a little later
    return !closeWhenDone;
}

void AppStoreDialog::reject() {
    if (mayClose()) QDialog::reject();
}
