// SPDX-License-Identifier: GPL-3.0-or-later
#include "window.h"
#include "appstoredialog.h"
#include "prefixstate.h"
#include "prefixgate.h"
#include "log.h"
#include <cstring>
#include <memory>
#include "mountdialog.h"
#include "appbrowser.h"
#include "prdialog.h"
#include "prefixdialog.h"
#include "fixverifypanel.h"
#include "nightlyruntime.h"
#include "nightlystore.h"
#include <QStandardItemModel>
#include "prefixinit.h"
#include "discovery.h"
#include "troubleshooting.h"
#include "dyldcachedialog.h"
#include "dyldcachestore.h"
#include "frameworkresources.h"
#include "systemresources.h"
#include "launchenv.h"
#include <QApplication>
#include <QCloseEvent>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QGridLayout>
#include <QButtonGroup>
#include <QComboBox>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMenu>
#include <QProgressBar>
#include <QPromise>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QSplitter>
#include <QTextEdit>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QToolButton>
#include <QPainter>
#include <QPixmap>
#include <QGuiApplication>
#include <QTimer>
#include <QStandardItemModel>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <QtConcurrent>

Window::Window(const QString &builderScript, bool mountAll, std::function<QList<SourceMount>()> provider) : mountProvider(std::move(provider)) {
    prefixBuilderScript = builderScript;
    setWindowTitle("Darling Launcher — host application");
    resize(1050, 720);
    restoreGeometry(QSettings("cristim", "darling-launcher").value("windowGeometry").toByteArray());
    auto *central = new QWidget;
    auto *rootLayout = new QVBoxLayout(central);
    auto *settingsButton = new QPushButton("Settings…"); settingsButton->setObjectName("openSettings");
    prefixChoices = new QComboBox; prefixChoices->setObjectName("prefixChoices"); prefixChoices->setMinimumContentsLength(24); prefixChoices->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto *top = new QHBoxLayout; top->addWidget(new QLabel("Import and launch in")); top->addWidget(prefixChoices); appStore = new QPushButton; appStore->setObjectName("openAppStore"); top->addWidget(appStore); top->addStretch(); top->addWidget(settingsButton); rootLayout->addLayout(top);
    settingsDialog = new QDialog(this); settingsDialog->setObjectName("settingsDialog"); settingsDialog->setWindowTitle("Launcher settings"); settingsDialog->resize(860, 520);
    connect(settingsButton, &QPushButton::clicked, this, [this] { updateRuntimeChoices(); settingsDialog->show(); settingsDialog->raise(); settingsDialog->activateWindow(); });
    auto *appsPage = new QWidget; appsPage->setObjectName("appsPage");
    auto *settingsPage = settingsDialog;
    rootLayout->addWidget(appsPage);
    auto *layout = new QVBoxLayout(appsPage);
    auto *settingsLayout = new QVBoxLayout(settingsPage);
    settingsLayout->addWidget(new QLabel("The macOS source is detected automatically. Choose a different mounted volume here if needed."));
    auto *form = new QFormLayout;
    auto locationRow = [&](const QString &label, QLineEdit *&field, bool file) {
        auto *row = new QWidget;
        auto *box = new QHBoxLayout(row); box->setContentsMargins(0,0,0,0);
        field = new QLineEdit; box->addWidget(field);
        auto *browse = new QPushButton("Browse…"); box->addWidget(browse);
        connect(browse, &QPushButton::clicked, this, [this, field, file] {
            QString path = file ? QFileDialog::getOpenFileName(this, "Select Darling executable")
                                : QFileDialog::getExistingDirectory(this, "Select directory");
            if (!path.isEmpty()) field->setText(path);
        });
        form->addRow(label, row);
    };
    locationRow("Mounted macOS volume", volume, false);
    prefix = new QLineEdit(this); darling = new QLineEdit(this); runtimeRoot = new QLineEdit(this);
    for (QLineEdit *internal : {prefix, darling, runtimeRoot}) internal->hide();
    runtimeRoot->setObjectName("runtimeRootField");
    volume->setObjectName("volumeField"); prefix->setObjectName("prefixField"); darling->setObjectName("darlingField");
    sourceChoices = new QComboBox; sourceChoices->setObjectName("mountedSourceChoices"); form->addRow("Existing mounted volumes", sourceChoices);
    sourceSummary = new QLabel; sourceSummary->setObjectName("mountedSourceSummary"); sourceSummary->setWordWrap(true); settingsLayout->addWidget(sourceSummary);
    connect(sourceChoices, &QComboBox::activated, this, [this](int index) {
        const QString root = sourceChoices->itemData(index).toString();
        for (const auto &candidate : LauncherSources::candidates(mountProvider())) if (candidate.root == root && candidate.usable()) {
            volume->setText(root); refresh(); QSettings("cristim", "darling-launcher").setValue("volume", root); return;
        }
        updateSourceChoices();
    });
    runtimeChoices = new QComboBox; runtimeChoices->setObjectName("runtimeChoices"); form->addRow("Darling runtime", runtimeChoices);
    connect(runtimeChoices, &QComboBox::activated, this, [this](int index) { selectRuntime(runtimeChoices->itemData(index).toString(), runtimeChoices->itemData(index, Qt::UserRole + 1).toString()); });
    connect(darling, &QLineEdit::textChanged, this, &Window::updateRuntimeChoices);
    settingsLayout->addLayout(form);
    QSettings settings("cristim", "darling-launcher");
    volume->setText(settings.value("volume").toString());
    prefix->setText(settings.value("prefix").toString());
    darling->setText(settings.value("darling").toString());
    runtimeRoot->setText(settings.value("runtimeRoot").toString());
    const QString dataRoot = LauncherDiscovery::dataRoot();
    if (prefix->text().isEmpty()) prefix->setText(LauncherDiscovery::managedPrefix(dataRoot));
    volume->setPlaceholderText("Select a mounted source with apps or libraries");
    auto detectPaths = [this] {
        const auto detectedRuntimes = LauncherDiscovery::runtimes(LauncherDiscovery::roots(), {});
        volume->setText(LauncherSources::automaticSource(LauncherSources::candidates(mountProvider()), volume->text()));
        const QString system = QStandardPaths::findExecutable("darling");
        const QString systemPath = QFileInfo(system).canonicalFilePath();
        if (!system.isEmpty() && (systemPath.startsWith("/usr/") || systemPath.startsWith("/opt/")) && QFileInfo(darling->text()).canonicalFilePath() == systemPath && !QSettings("cristim", "darling-launcher").value("darlingAdopted", false).toBool()) { darling->clear(); runtimeRoot->clear(); }
        // A nightly is only ever the user's own pick: it is neither chosen for them nor replaced when it is gone.
        const bool nightly = !NightlyRuntime::id(darling->text()).isEmpty();
        if (!nightly && (darling->text().isEmpty() || !QFileInfo(darling->text()).isExecutable()))
            for (const auto &runtime : detectedRuntimes)
                if (NightlyRuntime::id(runtime.launcher).isEmpty()) { darling->setText(runtime.launcher); runtimeRoot->setText(runtime.installRoot); break; }
        if (runtimeRoot->text().isEmpty()) for (const auto &runtime : detectedRuntimes)
            if (runtime.launcher == darling->text()) { runtimeRoot->setText(runtime.installRoot); break; }
        QFile provenance(prefix->text() + "/.darling-launcher/build-provenance.json");
        if (!nightly && !prefix->text().isEmpty() && provenance.open(QIODevice::ReadOnly)) {
            auto data = QJsonDocument::fromJson(provenance.readAll()).object();
            QString launcher = data.value("launcher").toString();
            QString runtime = data.value("runtime_install_root").toString();
            if (QFileInfo(launcher).isExecutable()) darling->setText(launcher);
            if (QFileInfo(runtime).isDir()) runtimeRoot->setText(runtime);
        }
    };
    detectRuntime = detectPaths;
    detectPaths();
    updatePrefixChoices();
    connect(prefixChoices, &QComboBox::activated, this, [this, detectPaths](int index) {
        const QString path = prefixChoices->itemData(index).toString();
        if (path.isEmpty() || path == prefix->text()) return;
        if (activeProcesses > 0 || importRunning) { statusBar()->showMessage("Finish imports and stop this prefix’s processes before switching prefixes."); updatePrefixChoices(); return; }
        prefix->setText(path); pending.clear(); failedApps.clear(); outputs.clear(); diagnosed.clear(); recoveryOutcomes.clear(); launchChoices.clear(); recoveryActions.clear(); failurePreferencesShown.clear(); recoveryReady.clear(); detectPaths(); load();
        QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", path); settings.setValue("darling", darling->text()); settings.setValue("runtimeRoot", runtimeRoot->text());
        updatePrefixChoices();
        showPrefixUpdate(darling->text(), path);
    });
    connect(prefix, &QLineEdit::editingFinished, this, detectPaths);
    for (QLineEdit *field : {volume, prefix, darling, runtimeRoot})
        connect(field, &QLineEdit::editingFinished, this, [this] {
            QSettings settings("cristim", "darling-launcher");
            settings.setValue("volume", volume->text()); settings.setValue("prefix", prefix->text()); settings.setValue("darling", darling->text());
            settings.setValue("runtimeRoot", runtimeRoot->text());
        });
    auto *toolbar = new QGridLayout;
    auto *settingsToolbar = new QGridLayout;
    int actionCount = 0, settingsActionCount = 0;
    auto add = [&](const QString &title, auto callback) {
        auto *button = new QPushButton(title == "Create prefix" ? "Build and deploy Darling…" : title); button->setObjectName(title);
        if (title == "Scan volume" || title == "Stop selected prefix processes" || title == "Troubleshoot failed app…" || title == "Verify prefix" || title == "Repair prefix" || title == "Darling runtime…") {
            button->setText({}); button->setToolTip(title == "Scan volume" ? "Rescan the macOS volume" : title == "Stop selected prefix processes" ? "Stop all processes in this prefix" : title == "Verify prefix" ? "Verify this prefix: run basic checks inside it" : title == "Repair prefix" ? "Repair this prefix: restart it, re-initialize it and verify it" : title == "Darling runtime…" ? "Build, update or choose the Darling runtime" : "Troubleshoot this failed app"); button->setFixedSize(26, 26); button->setParent(this); button->hide();
            connect(button, &QPushButton::clicked, this, callback);
            return button;
        }
        bool setting = title == "Create prefix" || title == "Initialize selected prefix" || title == "Detect mounted macOS volumes" || title == "Mount macOS source…" || title == "Stop background agents" || title == "Launch recovery preferences…" || title == "dyld shared cache…";
        int &count = setting ? settingsActionCount : actionCount;
        (setting ? settingsToolbar : toolbar)->addWidget(button, count / 3, count % 3); ++count;
        connect(button, &QPushButton::clicked, this, callback);
        return button;
    };
    add("Launch recovery preferences…", [this] {
        LaunchChoicesDialog choices("future apps", hasMountedSource(), settingsDialog);
        choices.setSourceAvailability(hasMountedSource(), hasPossibleMacOSSource());
        connect(&choices, &LaunchChoicesDialog::mountRequested, this, [this] { findChild<QPushButton *>("Mount macOS source…")->click(); });
        connect(volume, &QLineEdit::textChanged, &choices, [this, &choices] { choices.setSourceAvailability(hasMountedSource(), hasPossibleMacOSSource()); });
        if (choices.exec() == QDialog::Accepted) LauncherTroubleshooting::saveRecoveryChoices(choices.choices());
    });
    add("dyld shared cache…", [this] {
        const QString key = selectedKey(); const AppEntry selected = entries.value(key);
        DyldCacheDialog cache(volume->text(), prefix->text(), DyldCacheStore::configuredRoot(),
                              {selected.name, selected.executable.isEmpty() ? QString() : selected.relativeBundle + "/Contents/MacOS/" + selected.executable}, settingsDialog);
        cache.exec();
    });
    connect(volume, &QLineEdit::textChanged, this, [this] { for (const auto &key : recoveryDialogs.keys()) updateRecovery(key); });
    auto *stopAgents = add("Stop background agents", [this] { for (auto *job : findChildren<BackgroundFix *>()) job->stop(); });
    // Shown while a fix runs, whatever the system could do when the launcher started.
    const auto showStopAgents = [this, stopAgents] {
        const auto jobs = findChildren<BackgroundFix *>();
        stopAgents->setVisible(std::any_of(jobs.begin(), jobs.end(), [](const BackgroundFix *job) { return job->isRunning(); }));
    };
    connect(BackgroundFix::jobs(), &BackgroundJobs::changed, this, showStopAgents); showStopAgents();
    add("Create prefix", [this] { openRuntimeBuilder(); });
    add("Initialize selected prefix", [this] {
        QString path = prefix->text();
        if (const QString why = PrefixInit::prefixError(path, volume->text()); !why.isEmpty()) { QMessageBox::warning(this, "Prefix", why); return; }
        // Only a nightly gets a time limit and a shutdown: another runtime may run as root, which cannot be killed from here.
        if (NightlyRuntime::id(darling->text()).isEmpty()) runCommand("Initialize prefix", {"shell", "/usr/bin/true"});
        else startPrefixInit(darling->text(), runtimeRoot->text(), path, [this] { load(); });
    });
    auto *scanButton = add("Scan volume", [this] {
        if (!QFileInfo(volume->text()).isDir()) { setBusy(false, "No mounted macOS source selected."); return; }
        refresh(); load();
    });
    add("Detect mounted macOS volumes", [this] {
        discoverMacPartitions(); updateSourceChoices(); refresh(); settingsDialog->show();
        setBusy(false, sourceSummary->text());
    });
    add("Mount macOS source…", [this] {
        if (!mountDialog) {
            mountDialog = new MountDialog(this, mountProvider);
            connect(mountDialog, &MountDialog::sourceMounted, this, [this](const QString &path) {
                volume->setText(path); updateSourceChoices(); refresh(); setBusy(false, "Selected mounted macOS source: " + path);
                QSettings("cristim", "darling-launcher").setValue("volume", path);
            });
        }
        mountDialog->show(); mountDialog->raise(); mountDialog->activateWindow();
    });
    auto *stopButton = add("Stop selected prefix processes", [this] { runCommand("Stop prefix", {"shutdown"}); });
    auto *verifyButton = add("Verify prefix", [this] { runPrefixMaintenance(false); });
    auto *repairButton = add("Repair prefix", [this] { runPrefixMaintenance(true); });
    auto *darlingButton = add("Darling runtime…", [this] { openRuntimeBuilder(true); });
    verifyButton->setIcon(style()->standardIcon(QStyle::SP_DialogApplyButton)); repairButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload)); darlingButton->setIcon(style()->standardIcon(QStyle::SP_ComputerIcon));
    troubleshoot = add("Troubleshoot failed app…", [this] { openTroubleshooting(); });
    auto *langidButton = add("Import language data", [this] { importLangid(); });
    langidButton->setToolTip("Copy macOS /usr/share/langid from the mounted source into the prefix (needed by apps such as Calculator)");
    auto *frameworksButton = add("Import framework resources", [this] { importFrameworkResources(); });
    frameworksButton->setToolTip("Copy the resource files (Info.plist, Resources) of macOS frameworks from the mounted source into the prefix; never executable code. Shows the total size first.");
    auto *systemResourcesButton = add("Import system resources", [this] { importSystemResources(); });
    systemResourcesButton->setToolTip("Copy macOS system resource data (for example SystemAppearance.bundle) from the mounted source into the prefix; never executable code. Shows the total size first.");
    add("Install Brewfile", [this] {
        QString source = QFileDialog::getOpenFileName(this, "Select Brewfile"); if (source.isEmpty()) return;
        QString p = prefix->text();
        QString brew = p + "/opt/homebrew/bin/brew";
        if (!QFileInfo(brew).isFile() || QFileInfo(brew).isSymLink()) { QMessageBox::warning(this, "Brewfile", "Native guest Homebrew is not installed in this prefix."); return; }
        QString guestPath, digest, error;
        if (!LauncherCore::stageBrewfile(p, source, &guestPath, &digest, &error)) { QMessageBox::warning(this, "Brewfile", error); return; }
        if (QMessageBox::question(this, "Run Brewfile?", "A Brewfile is Ruby code. Installing it runs that code in this prefix with your user's rights, and a Darling prefix can read and change your files.\n\n"
                "Only continue if you trust where this file came from.\n\nFile: " + source + "\nSHA-256 of the copy that will run: " + digest,
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) { QFile::remove(p + guestPath); return; }
        runCommand("Brewfile", {"exec", "/opt/homebrew/bin/brew", "bundle", "--file", guestPath});
    });
    settingsLayout->addLayout(settingsToolbar);
    auto *logPath = new QLabel("Diagnostic log (share it when reporting a problem): " + LauncherLog::path()); logPath->setObjectName("logPath"); logPath->setWordWrap(true); logPath->setTextInteractionFlags(Qt::TextSelectableByMouse); settingsLayout->addWidget(logPath); settingsLayout->addStretch();
    auto *closeSettings = new QDialogButtonBox(QDialogButtonBox::Close); settingsLayout->addWidget(closeSettings);
    connect(closeSettings, &QDialogButtonBox::rejected, settingsDialog, &QDialog::hide);
    setupBanner = new QWidget; setupBanner->setObjectName("setupBanner"); setupBanner->hide();
    auto *bannerLayout = new QHBoxLayout(setupBanner); bannerLayout->setContentsMargins(0, 0, 0, 0);
    setupStatus = new QLabel; setupStatus->setObjectName("setupStatus"); setupStatus->setWordWrap(true); bannerLayout->addWidget(setupStatus, 1);
    auto *showProgress = new QPushButton("Show progress"); showProgress->setObjectName("setupShowProgress"); bannerLayout->addWidget(showProgress);
    connect(showProgress, &QPushButton::clicked, this, [this] { openRuntimeBuilder(); });
    auto *hideWindow = new QPushButton("Hide until ready"); hideWindow->setObjectName("setupHide"); bannerLayout->addWidget(hideWindow);
    connect(hideWindow, &QPushButton::clicked, this, [this] { hide(); });
    auto *haveDarling = new QPushButton("I already have Darling…"); haveDarling->setObjectName("setupSelectRuntime"); bannerLayout->addWidget(haveDarling);
    connect(haveDarling, &QPushButton::clicked, this, &Window::offerExistingDarling);
    layout->addWidget(setupBanner);
    auto *split = new QSplitter(Qt::Horizontal); browserSplitter = split; split->setObjectName("browserSplitter");
    auto *sourcePane = new QWidget; auto *sourceLayout = new QVBoxLayout(sourcePane);
    sourceLayout->addWidget(new QLabel("Available apps"));
    auto *sourceSearch = new QLineEdit; sourceSearch->setObjectName("sourceSearch"); sourceSearch->setPlaceholderText("Search available apps"); sourceSearch->setClearButtonEnabled(true);
    auto *sourceFilter = new QComboBox; sourceFilter->setObjectName("sourceFilter"); sourceFilter->addItems({"Not yet imported", "All apps"});
    sourceEmpty = new QLabel("Select a mounted macOS source in Settings, then choose apps to import."); sourceEmpty->setObjectName("sourceEmptyState"); sourceEmpty->setWordWrap(true); sourceLayout->addWidget(sourceEmpty);
    auto *chooseSource = new QPushButton("Choose macOS source…"); chooseSource->setObjectName("emptyChooseSource"); sourceLayout->addWidget(chooseSource);
    connect(chooseSource, &QPushButton::clicked, settingsButton, &QPushButton::click);
    auto viewButtons = [this](AppBrowser *browser, const QString &prefixName, const QString &settingKey) {
        auto icon = [this](bool grid) {
            QPixmap pixmap(16, 16); pixmap.fill(Qt::transparent); QPainter painter(&pixmap); painter.setPen(Qt::NoPen); painter.setBrush(palette().color(QPalette::ButtonText));
            if (grid) for (int row = 0; row < 2; ++row) for (int column = 0; column < 2; ++column) painter.drawRect(1 + column * 8, 1 + row * 8, 6, 6);
            else for (int row = 0; row < 3; ++row) painter.drawRect(1, 2 + row * 5, 14, 3);
            return QIcon(pixmap);
        };
        auto *box = new QWidget; auto *layout = new QHBoxLayout(box); layout->setContentsMargins(0, 0, 0, 0); layout->setSpacing(2);
        auto *group = new QButtonGroup(box);
        auto *list = new QToolButton; list->setObjectName(prefixName + "ListView"); list->setIcon(icon(false)); list->setToolTip("List view"); list->setCheckable(true);
        auto *grid = new QToolButton; grid->setObjectName(prefixName + "GridView"); grid->setIcon(icon(true)); grid->setToolTip("Grid view"); grid->setCheckable(true);
        group->addButton(list); group->addButton(grid); layout->addWidget(list); layout->addWidget(grid);
        connect(list, &QToolButton::clicked, this, [browser, settingKey] { browser->setGridView(false); QSettings("cristim", "darling-launcher").setValue(settingKey, false); });
        connect(grid, &QToolButton::clicked, this, [browser, settingKey] { browser->setGridView(true); QSettings("cristim", "darling-launcher").setValue(settingKey, true); });
        (QSettings("cristim", "darling-launcher").value(settingKey, false).toBool() ? grid : list)->click();
        return box;
    };
    auto *availableHeader = new SortHeader; availableHeader->setObjectName("availableSortHeader");
    available = new AppBrowser; available->setObjectName("availableApps");
    { auto *row = new QHBoxLayout; row->addWidget(sourceSearch, 1); row->addWidget(sourceFilter); row->addWidget(viewButtons(available, "", "gridView")); scanButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload)); row->addWidget(scanButton); scanButton->show(); sourceLayout->addLayout(row); }
    connect(appStore, &QPushButton::clicked, this, &Window::openAppStore);
    sourceLayout->addWidget(availableHeader); sourceLayout->addWidget(available);
    connect(available, &AppBrowser::visibleAppsChanged, this, [this, chooseSource](int count) { sourceEmpty->setVisible(count == 0); chooseSource->setVisible(count == 0 && volume->text().isEmpty()); sourceEmpty->setText(count > 0 ? QString() : available->count() > 0 ? "No apps to show. Everything may already be imported; choose All apps to see the full list." : volume->text().isEmpty() ? "No macOS source selected. Choose an existing readable mount in Settings, or explicitly mount a volume." : "No apps found on this source. Check the selected volume in Settings."); });
    connect(sourceSearch, &QLineEdit::textChanged, available, &AppBrowser::setSearch);
    connect(sourceFilter, &QComboBox::currentIndexChanged, this, [this](int index) { available->setFilter(index == 0 ? AppBrowser::Filter::NotImported : AppBrowser::Filter::All); });
    available->setFilter(AppBrowser::Filter::NotImported);
    auto *selectionHint = new QLabel("Ctrl+A selects all · Ctrl-click toggles · Shift-click selects a range"); selectionHint->setWordWrap(true); sourceLayout->addWidget(selectionHint);
    auto *importPane = new QWidget; auto *importLayout = new QVBoxLayout(importPane);
    auto *importTitle = new QLabel("Imported apps — drag selected apps here to import"); importTitle->setWordWrap(true); importLayout->addWidget(importTitle);
    auto *appSearch = new QLineEdit; appSearch->setObjectName("appSearch"); appSearch->setPlaceholderText("Search imported apps"); appSearch->setClearButtonEnabled(true);
    auto *appFilter = new QComboBox; appFilter->setObjectName("appFilter"); appFilter->addItems({"All imported apps", "Running", "Failed"});
    importedEmpty = new QLabel("Drag apps from the left into this pane to import them. Double-click an app to launch it, or drag it over the bin to delete it."); importedEmpty->setObjectName("importedEmptyState"); importedEmpty->setWordWrap(true);
    apps = new ImportedBrowser; apps->setObjectName("importedApps");
    importedEmpty->setParent(apps->viewport()); importedEmpty->setAlignment(Qt::AlignCenter); importedEmpty->setAttribute(Qt::WA_TransparentForMouseEvents);
    { auto *overlay = new QVBoxLayout(apps->viewport()); overlay->addWidget(importedEmpty); }
    connect(apps, &AppBrowser::visibleAppsChanged, this, [this](int count) { importedEmpty->setVisible(count == 0); importedEmpty->setText(apps->count() > 0 ? "No imported apps match this search or filter." : "Drag apps from the left into this pane to import them. Double-click an app to launch it, or drag it over the bin to delete it."); });
    connect(appSearch, &QLineEdit::textChanged, apps, &AppBrowser::setSearch);
    connect(appFilter, &QComboBox::currentIndexChanged, this, [this](int index) { apps->setFilter(index == 1 ? AppBrowser::Filter::Running : index == 2 ? AppBrowser::Filter::Failed : AppBrowser::Filter::All); });
    connect(apps, &ImportedBrowser::bundlesDropped, this, &Window::importBundles);
    connect(apps, &ImportedBrowser::pathsDropped, this, [this](const QStringList &paths) {
        const QString root = QFileInfo(volume->text()).canonicalFilePath();
        QStringList bundles; QStringList rejected;
        for (const QString &path : paths) {
            const QString canonical = QFileInfo(path).canonicalFilePath();
            if (!root.isEmpty() && canonical.startsWith(root + '/') && canonical.endsWith(".app") && QFileInfo(canonical).isDir()) bundles << canonical.mid(root.size() + 1);
            else rejected << QFileInfo(path).fileName();
        }
        LauncherLog::write("import", "file manager drop: " + paths.join(", ") + (rejected.isEmpty() ? QString() : " (rejected: " + rejected.join(", ") + ")"));
        if (!rejected.isEmpty()) statusBar()->showMessage("Only .app folders from the selected macOS volume can be imported: " + rejected.join(", "));
        if (!bundles.isEmpty()) importBundles(bundles);
    });
    troubleshoot->setParent(apps->viewport()); troubleshoot->setIcon(style()->standardIcon(QStyle::SP_MessageBoxWarning)); troubleshoot->hide();
    apps->viewport()->setMouseTracking(true); apps->viewport()->installEventFilter(this); troubleshoot->installEventFilter(this);
    connect(apps, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) { launch(item->data(Qt::UserRole).toString()); });
    auto *importedHeader = new SortHeader(nullptr, true); importedHeader->setObjectName("importedSortHeader"); apps->setStatusColumnWidth(SortHeader::StatusColumnWidth);
    { auto *row = new QHBoxLayout; row->addWidget(appSearch, 1); row->addWidget(appFilter); row->addWidget(viewButtons(apps, "imported", "importedGridView")); importLayout->addLayout(row); }
    importLayout->addWidget(importedHeader); importLayout->addWidget(apps);
    auto sortBy = [](SortHeader *header, AppBrowser *browser, const QString &key) {
        auto apply = [header, browser, key](bool bySize, bool descending) { browser->setSorting(bySize, descending); QSettings("cristim", "darling-launcher").setValue(key, (bySize ? 2 : 0) + (descending ? 1 : 0)); Q_UNUSED(header); };
        connect(header, &SortHeader::sortChanged, browser, apply);
        const int saved = qBound(0, QSettings("cristim", "darling-launcher").value(key, 0).toInt(), 3);
        QSignalBlocker blocker(header); header->setSort(saved >= 2, saved % 2); browser->setSorting(saved >= 2, saved % 2);
    };
    sortBy(availableHeader, available, "appSort"); sortBy(importedHeader, apps, "importedSort");
    auto *trashRow = new QHBoxLayout;
    trashNotice = new QLabel; trashNotice->setObjectName("trashNotice"); trashNotice->setWordWrap(true); trashRow->addWidget(trashNotice);
    undoTrash = new QPushButton("Undo"); undoTrash->setObjectName("undoTrash"); undoTrash->hide(); trashRow->addWidget(undoTrash);
    connect(undoTrash, &QPushButton::clicked, this, [this] {
        if (importRunning) { statusBar()->showMessage("Wait for the import before restoring apps."); return; }
        QList<LauncherCore::TrashReceipt> remaining;
        for (const auto &receipt : trashedApps) { QString error; if (!LauncherCore::restoreApp(receipt, &error)) { remaining << receipt; QMessageBox::warning(this, "Restore app", error); } }
        trashedApps = remaining; undoTrash->setVisible(!remaining.isEmpty()); trashNotice->setText(remaining.isEmpty() ? "Apps restored" : "Some apps could not be restored"); load();
    });
    trashRow->addStretch();
    { QPixmap cross(16, 16); cross.fill(Qt::transparent); QPainter painter(&cross); painter.setRenderHint(QPainter::Antialiasing); QPen pen(QColor(200, 65, 65), 2.5); painter.setPen(pen); painter.drawLine(3, 3, 13, 13); painter.drawLine(13, 3, 3, 13); stopButton->setIcon(QIcon(cross)); }
    for (auto *button : {verifyButton, repairButton, darlingButton, stopButton}) { trashRow->addWidget(button); button->show(); }
    auto *trash = new TrashTarget; trash->setObjectName("appTrash"); trashRow->addWidget(trash); importLayout->addLayout(trashRow);
    connect(trash, &TrashTarget::bundlesDropped, this, [this](const QStringList &bundles) {
        if (importRunning) { QMessageBox::warning(this, "Import in progress", "Finish the current import before removing apps."); return; }
        for (const auto &key : bundles) {
            if (runningApps.contains(key)) { QMessageBox::warning(this, "App still running", "Stop the selected prefix before removing a running app."); continue; }
            QString error; LauncherCore::TrashReceipt receipt; if (!LauncherCore::trashApp(prefix->text(), key, &error, &receipt)) QMessageBox::warning(this, "App trash", error);
            else {
                const bool moved = !receipt.trashedPath.isEmpty();
                if (moved) { trashedApps << receipt; undoTrash->show(); }
                trashNotice->setText(moved ? "Moved to private trash — recoverable" : "Removed from the list: the app was not there");
                pending.remove(key); failedApps.remove(key); closeRecovery(key);
                setBusy(false, (moved ? "Moved app to this prefix’s trash: " : "Removed the entry of a missing app: ") + key);
            }
        } load();
    });
    split->addWidget(sourcePane); split->addWidget(importPane); split->setStretchFactor(1, 2);
    layout->addWidget(split);
    layout->addLayout(toolbar);
    split->restoreState(settings.value("splitterState").toByteArray());
    connect(apps, &QListWidget::itemSelectionChanged, this, &Window::updateContribution);
    progress = new QProgressBar; progress->setRange(0, 1); progress->setValue(0); progress->hide(); layout->addWidget(progress);
    setCentralWidget(central);
    discoverMacPartitions(); updateSourceChoices(); load();
    StoreSession::removeLeftovers(settings.value("knownPrefixes").toStringList()); // load() has added the current one
    statusBar()->showMessage(sourceSummary->text());
    connect(prefix, &QLineEdit::textChanged, this, [this] { pending.clear(); failedApps.clear(); outputs.clear(); diagnosed.clear(); recoveryOutcomes.clear(); launchChoices.clear(); recoveryActions.clear(); failurePreferencesShown.clear(); recoveryReady.clear(); for (auto dialog : recoveryDialogs) if (dialog) dialog->close(); recoveryDialogs.clear(); updatePrefixChoices(); updateContribution(); });
    auto *mountRefresh = new QTimer(this); mountRefresh->setInterval(3000);
    connect(mountRefresh, &QTimer::timeout, this, &Window::updateSourceChoices); mountRefresh->start();
    if (mountAll) QTimer::singleShot(0, this, [this] {
        settingsDialog->show(); findChild<QPushButton *>("Mount macOS source…")->click();
        mountDialog->mountAllWhenReady();
    });
}
bool Window::waitForPrefixCheck() {
    if (maintenanceRunning) statusBar()->showMessage("Wait for the prefix check to finish before importing.");
    return maintenanceRunning;
}
void Window::runPrefixMaintenance(bool repair) {
    const QString label = repair ? "Repair prefix" : "Verify prefix", launcher = darling->text(), runtime = runtimeRoot->text(), path = prefix->text();
    if (const QString broken = NightlyRuntime::error(launcher); !broken.isEmpty()) { QMessageBox::warning(this, label, broken); return; }
    if (!QFileInfo(launcher).isExecutable() || !QDir::isAbsolutePath(path) || !QFileInfo(path).isDir()) { QMessageBox::warning(this, label, "Select an executable Darling launcher and an existing prefix first."); return; }
    // both run guests, and Repair stops them first: never in the middle of an import
    const auto busy = [this] {
        if (importRunning) statusBar()->showMessage("Wait for the import to finish before verifying or repairing the prefix.");
        return importRunning || maintenanceRunning;
    };
    if (busy()) return;
    if (repair && (!runningApps.isEmpty() || activeProcesses > 0) && QMessageBox::question(this, label, "Repairing stops every process in this prefix, including running apps. Continue?") != QMessageBox::Yes) return;
    if (busy()) return; // the question ran the event loop: a queued import may have started
    if (repair) ++stopRequests; // it stops the prefix, so a start still being checked is dropped, as after Stop
    maintenanceRunning = true; setBusy(true, label + ": running checks inside the prefix…");
    auto *watcher = new QFutureWatcher<QList<LauncherCore::PrefixCheck>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, label, repair] {
        const auto checks = watcher->result(); watcher->deleteLater(); maintenanceRunning = false;
        int failed = 0; QString text;
        for (const auto &item : checks) { if (!item.ok) ++failed; text += (item.ok ? "OK      " : "FAILED  ") + item.name + (item.ok || item.detail.isEmpty() ? QString() : ": " + item.detail) + '\n'; }
        LauncherLog::write("maintenance", label + (failed ? " found " + QString::number(failed) + " problem(s)\n" : " passed\n") + text);
        setBusy(activeProcesses > 0, label + (failed ? ": " + QString::number(failed) + " check(s) failed" : ": all checks passed"));
        auto *box = new QMessageBox(failed ? QMessageBox::Warning : QMessageBox::Information, label, failed ? QString::number(failed) + " check(s) failed." + (repair ? "" : " Use Repair prefix to restart and re-initialize it.") : "All checks passed.", QMessageBox::Ok, this);
        box->setObjectName("maintenanceResult"); box->setDetailedText(text); box->setAttribute(Qt::WA_DeleteOnClose); box->open();
    });
    watcher->setFuture(QtConcurrent::run([repair, launcher, runtime, path] { return repair ? LauncherCore::repairPrefix(launcher, runtime, path) : LauncherCore::checkPrefix(launcher, runtime, path); }));
}
void Window::openRuntimeBuilder(bool fresh, bool automatic) {
    if (fresh && prefixDialog && !prefixDialog->isBusy()) { delete prefixDialog; prefixDialog = nullptr; }
    if (!prefixDialog) {
        prefixDialog = new PrefixDialog(volume->text(), prefixBuilderScript, this);
        connect(prefixDialog, &PrefixDialog::finished, this, [this] { show(); raise(); activateWindow(); });
        connect(prefixDialog, &PrefixDialog::prefixReady, this, [this] { notifyDesktop("Darling is ready", "The runtime and prefix are prepared. Your apps can run now."); });
        connect(prefixDialog, &PrefixDialog::failed, this, [this](const QString &message) { notifyDesktop("Darling setup failed", message); });
        connect(prefixDialog, &PrefixDialog::failed, this, [this](const QString &message) { setupStatus->setText("Darling setup failed: " + message + " Open the progress for details, then retry."); setupBanner->show(); });
        connect(prefixDialog, &PrefixDialog::prefixReady, this, [this](const QString &path, const QString &launcher, const QString &runtime) {
            prefix->setText(path); darling->setText(launcher); runtimeRoot->setText(runtime); load();
            QSettings settings("cristim", "darling-launcher"); settings.setValue("prefix", path); settings.setValue("darling", launcher); settings.setValue("runtimeRoot", runtime);
            setupBanner->hide();
            setBusy(activeProcesses > 0 || importRunning, "New isolated prefix and runtime ready: " + path);
            importQueued();
        });
    }
    if (automatic) { if (!prefixDialog->isBusy()) prefixDialog->startAutomatically(); return; }
    prefixDialog->show(); prefixDialog->raise(); prefixDialog->activateWindow();
}
void Window::offerRuntimeSetup() {
    if (!NightlyRuntime::id(darling->text()).isEmpty()) {
        const QString broken = NightlyRuntime::error(darling->text());
        if (!broken.isEmpty()) { setupStatus->setText(broken); setupBanner->show(); LauncherLog::write("app", broken); }
        return; // never replaced by another runtime behind the user's back
    }
    QString root = runtimeRoot->text();
    if (root.isEmpty()) { QDir install(QFileInfo(darling->text()).absolutePath()); install.cdUp(); root = install.absolutePath(); }
    if (QFileInfo(darling->text()).isExecutable() && QFileInfo(root + "/libexec/darling/private/etc").isDir()) return;
    if (prefixDialog && prefixDialog->isBusy()) { setupBanner->show(); return; }
    const QString source = QFileInfo(volume->text()).canonicalFilePath(), path = LauncherDiscovery::dataRoot();
    if (!source.isEmpty() && (path == source || path.startsWith(source + '/'))) { setupStatus->setText("The launcher folder " + path + " is inside the mounted macOS source; Darling was not set up."); setupBanner->show(); return; }
    setupStatus->setText("Darling is still being prepared (clone, build and prefix setup) and this takes a while. Please wait: you can hide this window and a notification will bring it back when everything is ready. Apps you drop meanwhile stay grayed out and import automatically.");
    setupBanner->show();
    LauncherLog::write("app", "no usable Darling runtime; starting automatic setup");
    openRuntimeBuilder(true, true);
}
void Window::offerExistingDarling() {
    if (prefixDialog && prefixDialog->isBusy()) { statusBar()->showMessage("Darling is being set up in the background; wait for it to finish first."); return; }
        auto *existing = new QDialog(this); existing->setObjectName("existingDarling"); existing->setWindowTitle("Use existing Darling"); existing->setAttribute(Qt::WA_DeleteOnClose);
        auto *box = new QVBoxLayout(existing); auto *form = new QFormLayout; box->addLayout(form);
        auto row = [&](const QString &label, const QString &name, const QString &placeholder) {
            auto *edit = new QLineEdit; edit->setObjectName(name); edit->setPlaceholderText(placeholder);
            auto *browse = new QPushButton("Browse…"); auto *line = new QWidget; auto *hbox = new QHBoxLayout(line); hbox->setContentsMargins(0, 0, 0, 0); hbox->addWidget(edit); hbox->addWidget(browse);
            connect(browse, &QPushButton::clicked, existing, [existing, edit, label] { const QString path = QFileDialog::getExistingDirectory(existing, label); if (!path.isEmpty()) edit->setText(path); });
            form->addRow(label, line); return edit;
        };
        auto *checkout = row("Darling checkout root", "existingCheckout", "Folder containing build/src/startup/darling");
        auto *existingPrefix = row("Darling prefix (optional)", "existingPrefix", "Leave empty to create " + LauncherDiscovery::managedPrefix(LauncherDiscovery::dataRoot()));
        auto *message = new QLabel; message->setObjectName("existingMessage"); message->setWordWrap(true); box->addWidget(message);
        auto *use = new QPushButton("Use these"); use->setObjectName("useExistingDarling"); box->addWidget(use);
        connect(use, &QPushButton::clicked, existing, [this, existing, checkout, existingPrefix, message] {
            auto found = LauncherDiscovery::runtimes({QDir::cleanPath(checkout->text())}, {});
            // Installed runtimes and nightlies are found too; only the checkout's own builds count here.
            found.removeIf([checkout](const auto &runtime) { return !runtime.launcher.startsWith(QDir::cleanPath(checkout->text()) + '/'); });
            if (checkout->text().isEmpty() || found.isEmpty()) { message->setText("No built Darling found there. Expected build/src/startup/darling next to image/usr/local or install/usr/local."); return; }
            const QString chosenPrefix = QDir::cleanPath(existingPrefix->text());
            if (!existingPrefix->text().isEmpty()) {
                const QString source = QFileInfo(volume->text()).canonicalFilePath(), canonical = QFileInfo(chosenPrefix).canonicalFilePath();
                if (!QDir::isAbsolutePath(chosenPrefix) || !QFileInfo(chosenPrefix).isDir()) { message->setText("The prefix must be an existing folder."); return; }
                if (!source.isEmpty() && (canonical == source || canonical.startsWith(source + '/'))) { message->setText("The prefix cannot be inside the macOS source volume."); return; }
            }
            if (!existingPrefix->text().isEmpty()) prefix->setText(chosenPrefix);
            darling->setText(found.first().launcher); runtimeRoot->setText(found.first().installRoot);
            QSettings settings("cristim", "darling-launcher"); settings.setValue("darling", darling->text()); settings.setValue("runtimeRoot", runtimeRoot->text()); settings.setValue("prefix", prefix->text()); settings.setValue("darlingAdopted", true);
            LauncherLog::write("app", "using existing Darling " + darling->text() + " with prefix " + prefix->text());
            existing->close(); if (setupBanner) setupBanner->hide(); updatePrefixChoices(); load(); importQueued(); showPrefixUpdate(darling->text(), prefix->text());
        });
        existing->open();
}
void Window::showQueuedImports() {
    for (const QString &bundle : queuedImports) {
        QString name = QFileInfo(bundle).completeBaseName(); QIcon icon;
        for (int i = 0; i < available->count(); ++i) if (available->item(i)->data(Qt::UserRole).toString() == bundle) { name = available->item(i)->text(); icon = available->item(i)->icon(); break; }
        apps->addPending(bundle, name, icon);
    }
}
void Window::notifyDesktop(const QString &title, const QString &body) {
    const QString tool = QStandardPaths::findExecutable("notify-send");
    LauncherLog::write("app", "notification: " + title + " - " + body);
    if (!tool.isEmpty() && QGuiApplication::platformName() != "offscreen") QProcess::startDetached(tool, {"--app-name", "Darling Launcher", title, body});
}
void Window::importQueued() {
    if (queuedImports.isEmpty() || (prefixDialog && prefixDialog->isBusy())) return;
    QTimer::singleShot(0, this, [this] {
        // importBundles would refuse: keep the queue and try again
        if (importRunning || maintenanceRunning) { QTimer::singleShot(500, this, &Window::importQueued); return; }
        const QStringList names = queuedImports; queuedImports.clear();
        importBundles(names);
    });
}
Window::~Window() {
    for (auto *process : findChildren<QProcess *>(QString(), Qt::FindDirectChildrenOnly)) process->disconnect(this);
}

void Window::updatePrefixChoices() {
    QSettings settings("cristim", "darling-launcher");
    QStringList paths = settings.value("knownPrefixes").toStringList();
    const QString managed = LauncherDiscovery::dataRoot() + "/prefixes";
    for (const auto &entry : QDir(managed).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) paths << entry.absoluteFilePath();
    if (!prefix->text().isEmpty()) paths.prepend(prefix->text());
    paths.removeDuplicates(); QStringList valid;
    QSignalBlocker blocker(prefixChoices); prefixChoices->clear();
    for (const auto &path : paths) if (QDir::isAbsolutePath(path) && path != "/" && (path == prefix->text() || (QFileInfo(path).isDir() && !QFileInfo(path).isSymLink()))) {
        valid << path; prefixChoices->addItem(QFileInfo(path).fileName(), path); prefixChoices->setItemData(prefixChoices->count() - 1, path, Qt::ToolTipRole);
    }
    prefixChoices->setCurrentIndex(prefixChoices->findData(prefix->text())); prefixChoices->setToolTip(prefix->text());
    settings.setValue("knownPrefixes", valid);
    updateAppStoreButton();
}

void Window::updateSourceChoices() {
    const auto items = LauncherSources::candidates(mountProvider());
    const QString previous = volume->text();
    const QString chosen = LauncherSources::automaticSource(items, previous);
    QSignalBlocker blocker(sourceChoices); sourceChoices->clear(); sourceChoices->addItem("Choose a usable mounted source…", QString());
    int usable = 0; QStringList signature, usableRoots;
    for (const auto &item : items) {
        sourceChoices->addItem(item.description(), item.root);
        signature << item.description();
        if (item.usable()) { ++usable; usableRoots << item.root; }
        else if (auto *model = qobject_cast<QStandardItemModel *>(sourceChoices->model())) model->item(sourceChoices->count() - 1)->setEnabled(false);
    }
    if (usable == 0) sourceChoices->setItemText(0, items.isEmpty() ? "No mounted macOS volumes" : "No usable sources — mounted volumes have no app/library directories");
    int index = usableRoots.contains(chosen) ? sourceChoices->findData(chosen) : 0; sourceChoices->setCurrentIndex(index < 0 ? 0 : index);
    sourceSummary->setText(items.isEmpty() ? "No mounted macOS volumes detected." : QString::number(items.size()) + " mounted volumes detected; " + QString::number(usable) + " suitable for app or library import. " + (usable > 1 ? "Choose a source; multiple usable volumes are mounted." : usable == 0 ? "These mounts contain no readable app/library directories." : "The usable source is selected automatically."));
    if (chosen != previous) { volume->setText(chosen); QSettings("cristim", "darling-launcher").setValue("volume", chosen); }
    QString updated = signature.join('\n');
    if (!sourceChoicesInitialized || chosen != previous || updated != sourceSignature) refresh();
    sourceChoicesInitialized = true; sourceSignature = updated;
    for (const auto &key : recoveryDialogs.keys()) updateRecovery(key);
}

void Window::updateContribution() {
    const QString key = selectedKey();
    updateRecovery(key);
}

void Window::setBusy(bool busy, const QString &message) { busy = busy || importRunning; progress->setRange(0, busy ? 0 : 1); if (!busy) progress->setValue(1); progress->setVisible(busy); statusBar()->showMessage(message); updateAppStoreButton(); }
void Window::updateAppStoreButton() {
    if (!appStore) return;
    const QString path = prefix->text();
    const bool ready = QDir::isAbsolutePath(path) && path != "/" && QFileInfo(path).isDir();
    appStore->setEnabled(ready);
    appStore->setText(ready ? "App Store…" : "App Store… (no prefix yet)");
    appStore->setToolTip(ready ? "Get apps from the App Store and install them into this prefix"
                               : "Create or select a prefix first: apps from the App Store are installed into it.");
}
void Window::openAppStore() {
    if (appStoreDialog && appStoreDialog->isVisible()) { appStoreDialog->raise(); appStoreDialog->activateWindow(); return; }
    delete appStoreDialog; // a closed one is kept until now, so that no close deletes it under a question of its own
    StoreOptions options;
    options.dataRoot = LauncherDiscovery::dataRoot();
    options.prefix = prefix->text();
    options.runtimeTree = LauncherCore::runtimeTree(runtimeRoot->text(), darling->text());
    if (appStoreOptions) appStoreOptions(options);
    const auto gate = [this, path = options.prefix](std::function<void()> go, std::function<void(const QString &)> refused) {
        passAppStoreInstall(path, go, refused);
    };
    appStoreDialog = new AppStoreDialog(options, gate, this);
    connect(appStoreDialog, &AppStoreDialog::installing, this, [this](bool running) {
        importRunning = running; // imports, launches, trash, restore and prefix changes wait
        setBusy(running || activeProcesses > 0, running ? "Installing from the App Store…" : "The App Store install ended.");
        if (!running) load();
    });
    appStoreDialog->show();
}
void Window::passAppStoreInstall(const QString &path, std::function<void()> go, std::function<void(const QString &)> refused) {
    if (importRunning) return refused("An import is already in progress.");
    if (maintenanceRunning) return refused("Wait for the prefix check to finish.");
    if (prefix->text() != path) return refused("The selected prefix changed. Open the App Store again.");
    // Asked here, so that nothing is bought that then cannot be installed.
    if (LauncherCore::runtimeTree(runtimeRoot->text(), darling->text()).isEmpty()) return refused("Select a Darling runtime first.");
    const auto retry = [this, path, go, refused] {
        setBusy(activeProcesses > 0, "The prefix was stopped."); // stays when nothing follows: cancelled, or refused
        passAppStoreInstall(path, go, refused);
    };
    if (stopFirst(path, retry, refused)) return;
    go();
}
void Window::refresh() {
    const QString source = volume->text(); const int generation = ++scanGeneration;
    available->showPreviews({});
    if (source.isEmpty() || !QFileInfo(source).isDir()) return;
    auto *watcher = new QFutureWatcher<QList<AppPreview>>(this);
    setBusy(true, "Reading application names, icons and sizes…");
    connect(watcher, &QFutureWatcher<QList<AppPreview>>::finished, this, [this, watcher, generation, source] {
        auto previews = watcher->result(); watcher->deleteLater();
        if (generation != scanGeneration || volume->text() != source) return;
        available->showPreviews(previews);
        QStringList imported; for (const auto &entry : entries) imported << entry.sourceRelative;
        available->setImportedBundles(imported); setBusy(activeProcesses > 0 || importRunning, QString::number(previews.size()) + " apps available");
    });
    watcher->setFuture(QtConcurrent::run([source] {
        QList<AppPreview> previews;
        for (const QString &name : LauncherCore::discoverApps(source)) {
            auto preview = LauncherCore::appPreview(source, name);
            if (!preview.relativeBundle.isEmpty()) previews << preview;
        }
        return previews;
    }));
}
void Window::importDependency(const QString &key, const QString &source, const QString &destination) {
    if (prefix->text() != destination || volume->text() != source) { statusBar()->showMessage("The dependency popup belongs to a different source or prefix. Reopen it for the current selection."); return; }

    if (!pending.contains(key)) { QMessageBox::information(this, "Diagnosis", "Select an app with a missing loader dependency."); return; }
    if (runningApps.contains(key)) { QMessageBox::information(this, "Diagnosis", "The launch process is still running after the loader error. Choose Stop selected prefix processes, then retry. This stops all apps in this prefix."); return; }
    if (importRunning) { statusBar()->showMessage("An import is already in progress."); return; }
    if (waitForPrefixCheck()) return;
    if (stopFirst(destination, [this, key, source, destination] { importDependency(key, source, destination); },
                  [this, key](const QString &message) { updateRecovery(key, message); })) return;
    const auto missing = pending.value(key);
    QJsonObject step{{"symbol", missing.symbol}, {"failure", missing.missingLibrary ? "missing library" : "missing symbol"}, {"library", missing.expectedIn}, {"referencedFrom", missing.referencedFrom}, {"action", "imported from selected volume"}, {"loaderOutput", outputs.value(key)}};
    step.insert("sourceVolume", source); step.insert("sourceLibrary", source + missing.expectedIn); step.insert("destinationPrefix", destination);
    auto *watcher = new QFutureWatcher<QString>(this);
    importRunning = true; setBusy(true, "Importing library…"); updateRecovery(key, "Importing the selected dependency…");
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, key, step, destination] {
        QString error = watcher->result(); watcher->deleteLater(); importRunning = false;
        if (!error.isEmpty()) {
            setBusy(activeProcesses > 0, "Library import failed: see the dependency popup.");
            updateRecovery(key, error); return;
        }
        QJsonObject catalog;
        LauncherCore::readCatalog(destination, &catalog, &error); // unreadable: no records, and nothing is saved
        auto records = catalog.value("apps").toArray();
        QJsonArray recordedChain; bool found = false;
        for (int index = 0; index < records.size(); ++index) {
            auto record = records[index].toObject();
            if (record.value("bundle").toString() != key) continue;
            recordedChain = record.value("chain").toArray(); recordedChain.append(step);
            record.insert("chain", recordedChain); records[index] = record; found = true; break;
        }
        catalog.insert("apps", records);
        if (!found || !LauncherCore::saveCatalog(destination, catalog, &error)) {
            setBusy(activeProcesses > 0, "Library copied, but dependency recording failed; see popup."); updateRecovery(key, error); return;
        }
        if (prefix->text() != destination) {
            setBusy(activeProcesses > 0, "Library imported and recorded in " + destination + ". Select that prefix to retry."); return;
        }
        chains[key] = recordedChain; pending.remove(key); updateContribution(); launch(key, true);
    });
    const QString runtime = LauncherCore::runtimeTree(runtimeRoot->text(), darling->text());
    watcher->setFuture(QtConcurrent::run([source, destination, runtime, missing] {
        QString error; LauncherCore::importLibrary(source, destination, runtime, missing.expectedIn, &error); return error;
    }));

}
bool Window::stopFirst(const QString &prefixPath, std::function<void()> retry, std::function<void(const QString &)> refused) {
    QString why;
    if (!PrefixState::prefixRunning(prefixPath, PrefixState::systemProcFs(), &why)) return false;
    const auto refuse = [this, refused](const QString &reason) {
        importRunning = false;
        const QString message = "Nothing was imported or installed: " + reason;
        setBusy(activeProcesses > 0, message);
        if (refused) refused(message);
    };
    importRunning = true; // no second import while the question is open
    for (QStringList running = PrefixState::prefixProcesses(prefixPath);;) {
        QString list = running.isEmpty() ? QString("The processes in it could not be listed.") : "Running in it:\n" + running.mid(0, 20).join('\n');
        if (running.size() > 20) list += QString("\n... and %1 more").arg(running.size() - 20);
        QMessageBox box(QMessageBox::Question, "Stop the prefix?",
            "Importing or installing needs a stopped prefix, and this one may be running (" + why + ").\n\n" + list +
            "\n\nStopping ends everything running in this prefix, including apps started from a terminal or another tool. "
            "An older Darling launcher may also stop other prefixes.\n\nStop it and continue?",
            QMessageBox::Yes | QMessageBox::No, appStoreDialog && appStoreDialog->isVisible() ? static_cast<QWidget *>(appStoreDialog.data()) : this);
        box.setTextFormat(Qt::PlainText);
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() != QMessageBox::Yes) { refuse("the prefix was left running."); return true; }
        // the answer covers what was listed: ask again when that is no longer what would be stopped
        const QStringList now = PrefixState::prefixProcesses(prefixPath);
        if (now == running) break;
        running = now;
    }
    if (!QFileInfo(darling->text()).isExecutable()) { refuse("select a Darling launcher to stop the prefix with."); return true; }
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    LaunchEnv::stripDyld(&env);
    QString error; // a nightly is shut down only with its own mode and runtime
    if (!LaunchEnv::useRuntime(LaunchEnv::Purpose::Stop, &env, darling->text(), runtimeRoot->text(), prefixPath, &error)) { refuse(error); return true; }
    auto *stop = new QProcess(this);
    stop->setProcessEnvironment(env);
    const auto finished = [this, stop, prefixPath, retry, refuse] {
        stop->deleteLater();
        if (PrefixState::prefixRunning(prefixPath)) { refuse("the prefix is still running after shutdown."); return; }
        importRunning = false;
        retry();
    };
    connect(stop, &QProcess::finished, this, finished);
    connect(stop, &QProcess::errorOccurred, this, [finished](QProcess::ProcessError error) { if (error == QProcess::FailedToStart) finished(); });
    QTimer::singleShot(60000, stop, [stop] { stop->kill(); });
    setBusy(true, "Stopping the prefix…");
    LauncherLog::write("launch", "stopping prefix " + prefixPath + " for an import, as confirmed");
    stop->start(darling->text(), {"shutdown"});
    return true;
}
void Window::importLangid() {
    if (importRunning) { statusBar()->showMessage("An import is already in progress."); return; }
    if (waitForPrefixCheck()) return;
    QString error;
    if (!LauncherCore::validateLocations(volume->text(), prefix->text(), &error)) { QMessageBox::warning(this, "Locations", error); return; }
    const QString v = volume->text(), p = prefix->text();
    if (stopFirst(p, [this] { importLangid(); })) return;
    auto *watcher = new QFutureWatcher<QPair<QStringList, QString>>(this);
    importRunning = true; setBusy(true, "Importing language data…");
    connect(watcher, &QFutureWatcher<QPair<QStringList, QString>>::finished, this, [this, watcher] {
        const auto result = watcher->result(); watcher->deleteLater(); importRunning = false;
        const QString message = !result.second.isEmpty() ? result.second
            : result.first.isEmpty() ? QString("Language data is already present and identical; nothing copied.")
            : "Copied language data: " + result.first.join(", ");
        setBusy(activeProcesses > 0, message);
        if (!result.second.isEmpty()) QMessageBox::warning(this, "Language data", message);
    });
    const QString runtime = LauncherCore::runtimeTree(runtimeRoot->text(), darling->text());
    watcher->setFuture(QtConcurrent::run([v, p, runtime] {
        QStringList copied; QString failure;
        LauncherCore::importLangidData(v, p, runtime, &copied, &failure);
        return qMakePair(copied, failure);
    }));
}
void Window::importFrameworkResources() {
    runResourceImport("Framework resources", "frameworks", "framework resource files",
        [](const QString &v, const QString &p, FrameworkResources::Plan *plan, QString *error) { return FrameworkResources::buildPlan(v, p, plan, error); },
        [](const FrameworkResources::Plan &plan) { return FrameworkResources::summarize(plan); });
}
void Window::importSystemResources() {
    QString error;
    QList<SystemResources::Resource> table = SystemResources::resources(), listed;
    const QString listFile = SystemResources::listFilePath();
    if (!SystemResources::loadListFile(listFile, &listed, &error)) { QMessageBox::warning(this, "System resources", error); return; }
    for (const auto &r : listed)
        if (SystemResources::findResource(table, r) < 0) table.append(r);
    QDialog dialog(this);
    dialog.setObjectName("systemResourcesDialog");
    dialog.setWindowTitle("Import system resources");
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel("Choose what to copy from the macOS volume. The list is the built-in table plus the paths in\n" + listFile + "."));
    auto *boxes = new QVBoxLayout;
    layout->addLayout(boxes);
    const auto addBox = [boxes](const SystemResources::Resource &r) {
        QString label = r.name.startsWith('/') ? r.name : r.name + "  (/" + r.source + ")";
        label.replace('&', "&&");
        auto *box = new QCheckBox(label);
        box->setChecked(true); box->setProperty("resource", r.name);
        boxes->addWidget(box);
    };
    for (const auto &r : table) addBox(r);
    auto *add = new QLineEdit; add->setObjectName("addSystemResourcePath"); add->setPlaceholderText("Add path, for example /System/Library/CoreServices/Name.bundle");
    auto *addButton = new QPushButton("Add path…"); addButton->setObjectName("addSystemResourceButton");
    auto *row = new QHBoxLayout; row->addWidget(add); row->addWidget(addButton); layout->addLayout(row);
    connect(addButton, &QPushButton::clicked, &dialog, [&, add, addBox] {
        const QString text = add->text().trimmed();
        SystemResources::Resource r; QString why;
        if (!SystemResources::adHocResource(text, &r, &why)) { QMessageBox::warning(&dialog, "Add path", why); return; }
        if (SystemResources::findResource(table, r) >= 0) { add->clear(); return; }
        if (!SystemResources::appendToListFile(listFile, text, &why)) { QMessageBox::warning(&dialog, "Add path", why); return; }
        table.append(r); addBox(r); add->clear();
    });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted) return;
    QStringList chosen;
    for (auto *box : dialog.findChildren<QCheckBox *>()) if (box->isChecked()) chosen << box->property("resource").toString();
    if (chosen.isEmpty()) { statusBar()->showMessage("No system resource was selected."); return; }
    runResourceImport("System resources", "sysresources", "system resource files",
        [table, chosen](const QString &v, const QString &p, FrameworkResources::Plan *plan, QString *error) { return SystemResources::buildPlan(v, p, plan, error, chosen, table); },
        [](const FrameworkResources::Plan &plan) { return SystemResources::summarize(plan); });
}
// The measure, confirm and copy flow of the two resource imports. `what` completes "Copy ... (about N on disk)".
void Window::runResourceImport(const QString &title, const QString &logTag, const QString &what,
                               std::function<bool(const QString &, const QString &, FrameworkResources::Plan *, QString *)> planner,
                               std::function<QString(const FrameworkResources::Plan &)> summarize) {
    if (importRunning) { statusBar()->showMessage("An import is already in progress."); return; }
    if (waitForPrefixCheck()) return;
    QString error;
    if (!LauncherCore::validateLocations(volume->text(), prefix->text(), &error)) { QMessageBox::warning(this, "Locations", error); return; }
    const QString v = volume->text(), p = prefix->text();
    if (stopFirst(p, [=] { runResourceImport(title, logTag, what, planner, summarize); })) return;
    const QString runtime = LauncherCore::runtimeTree(runtimeRoot->text(), darling->text());
    if (runtime.isEmpty()) { QMessageBox::warning(this, title, "Select a Darling runtime first: the import skips what the runtime already provides."); return; }
    using Scan = QPair<FrameworkResources::Plan, QString>;
    using Copy = QPair<FrameworkResources::Result, QString>;
    auto *scan = new QFutureWatcher<Scan>(this);
    importRunning = true; setBusy(true, "Measuring " + title.toLower() + " (nothing is copied yet)…");
    connect(scan, &QFutureWatcher<Scan>::finished, this, [this, scan, v, p, runtime, title, logTag, what, summarize] {
        const auto plan = std::make_shared<FrameworkResources::Plan>(scan->result().first);
        const QString failure = scan->result().second; scan->deleteLater();
        const auto stop = [this, title](const QString &message, bool warn) {
            importRunning = false; setBusy(activeProcesses > 0, message);
            if (warn) QMessageBox::warning(this, title, message);
        };
        if (!failure.isEmpty()) { stop(failure, true); return; }
        const QString text = summarize(*plan);
        LauncherLog::write(logTag, "plan for " + v + " into " + p + "\n" + text);
        const QString blocked = FrameworkResources::requiredConflictMessages(*plan);
        if (plan->entries.isEmpty()) {
            const QString shadowed = FrameworkResources::shadowReport(*plan);
            if (!blocked.isEmpty()) stop((blocked + shadowed).trimmed(), true);
            else stop((plan->conflicts.isEmpty() ? title + " are already present; nothing to copy." : "Nothing to copy: the items that differ were left unchanged.") + (shadowed.isEmpty() ? QString() : "\n\n" + shadowed.trimmed()), !shadowed.isEmpty());
            return;
        }
        if (!plan->enoughSpace()) { stop("Not enough free space in the prefix.\n\n" + text, true); return; }
        const auto answer = QMessageBox::question(this, "Import " + title.toLower(),
            "Copy " + what + " (about " + FrameworkResources::formatBytes(plan->bytes) + " on disk) from the macOS volume into the prefix?\n\n" + text +
            "\nExisting files in the prefix are never replaced. No executable code is copied.");
        if (answer != QMessageBox::Yes) { stop(title + " import cancelled; nothing was copied.", false); return; }
        auto *copy = new QFutureWatcher<Copy>(this);
        setBusy(true, "Copying " + title.toLower() + "…");
        connect(copy, &QFutureWatcher<Copy>::finished, this, [this, copy, plan, stop, logTag, what, blocked] {
            const auto result = copy->result(); copy->deleteLater();
            const QString message = !result.second.isEmpty() ? result.second
                : QString("Copied %1 %2 (%3), %4 cloned.").arg(result.first.files).arg(what).arg(FrameworkResources::formatBytes(result.first.bytes)).arg(result.first.reflinked);
            const QString shown = blocked.isEmpty() || !result.second.isEmpty() ? message : message + "\n\n" + blocked.trimmed();
            LauncherLog::write(logTag, shown);
            stop(shown, !result.second.isEmpty() || !blocked.isEmpty());
        });
        copy->setFuture(QtConcurrent::run([v, p, runtime, plan] {
            FrameworkResources::Result result; QString failure;
            FrameworkResources::applyPlan(v, p, runtime, *plan, &result, &failure);
            return qMakePair(result, failure);
        }));
    });
    scan->setFuture(QtConcurrent::run([v, p, runtime, planner] {
        FrameworkResources::Plan plan; QString failure;
        if (planner(v, p, &plan, &failure)) FrameworkResources::excludeRuntime(&plan, runtime);
        return qMakePair(plan, failure);
    }));
}
void Window::importBundles(const QStringList &names) {
    if (names.isEmpty()) return;
    if (prefixDialog && prefixDialog->isBusy()) {
        for (const QString &name : names) if (!queuedImports.contains(name)) queuedImports << name;
        showQueuedImports();
        statusBar()->showMessage(QString::number(queuedImports.size()) + " app(s) waiting; they import when Darling is ready.");
        return;
    }
    if (importRunning) { statusBar()->showMessage("An app import is already in progress."); return; }
    if (waitForPrefixCheck()) return;
    QString error;
    if (!LauncherCore::validateLocations(volume->text(), prefix->text(), &error)) { QMessageBox::warning(this, "Locations", error); return; }
    if (stopFirst(prefix->text(), [this, names] { importBundles(names); })) return;
    auto *watcher = new QFutureWatcher<QPair<QList<AppEntry>, QString>>(this);
    importRunning = true; setBusy(true, "Importing selected apps…");
    for (const auto &name : names) available->setActivity(name, AppBrowser::State::Queued);
    available->setActivity(names.first(), AppBrowser::State::Importing);
    const QString v = volume->text(), p = prefix->text(), runtime = LauncherCore::runtimeTree(runtimeRoot->text(), darling->text());
    connect(watcher, &QFutureWatcher<QPair<QList<AppEntry>, QString>>::finished, this, [this, watcher, p, names] {
        for (const auto &name : names) available->setActivity(name, AppBrowser::State::Ready);
        auto result = watcher->result(); watcher->deleteLater(); importRunning = false;
        QJsonArray added;
        for (const auto &entry : result.first)
            added.append(QJsonObject{{"name", entry.name}, {"bundle", entry.relativeBundle}, {"executable", entry.executable}, {"source", entry.sourceRelative}, {"chain", QJsonArray{}}});
        QString error;
        if (!added.isEmpty() && !LauncherCore::recordApps(p, added, &error)) result.second += "\n" + error;
        if (prefix->text() == p) load();
        setBusy(activeProcesses > 0, result.second.isEmpty() ? "Import complete" : result.second);
        if (!result.second.isEmpty()) QMessageBox::warning(this, "Import", result.second);
    });
    connect(watcher, &QFutureWatcherBase::progressValueChanged, this, [this, v, names](int completed) {
        if (volume->text() != v) return;
        progress->setRange(0, names.size()); progress->setValue(completed);
        for (int index = 0; index < names.size(); ++index) available->setActivity(names[index], index < completed ? AppBrowser::State::Ready : index == completed ? AppBrowser::State::Importing : AppBrowser::State::Queued);
    });
    watcher->setFuture(QtConcurrent::run([v, p, runtime, names](QPromise<QPair<QList<AppEntry>, QString>> &promise) {
        promise.setProgressRange(0, names.size());
        QList<AppEntry> result; QString error;
        for (const QString &name : names) {
            AppEntry entry;
            if (!LauncherCore::importApp(v, p, runtime, name, &entry, &error)) break;
            result << entry;
            promise.setProgressValue(result.size());
        }
        promise.addResult(qMakePair(result, error));
    }));
}
void Window::updateRuntimeChoices() {
    const QSignalBlocker blocker(runtimeChoices);
    runtimeChoices->clear();
    const auto label = [](const QString &launcher) {
        const QString id = NightlyRuntime::id(launcher);
        return id.isEmpty() ? launcher : "darlinghq " + id + " (unsigned)";
    };
    for (const auto &runtime : LauncherDiscovery::runtimes(LauncherDiscovery::roots(), {})) {
        runtimeChoices->addItem(label(runtime.launcher), runtime.launcher);
        runtimeChoices->setItemData(runtimeChoices->count() - 1, runtime.installRoot, Qt::UserRole + 1);
    }
    // Installed nightlies that cannot be used are shown, not offered.
    for (const QString &id : NightlyStore::ids(LauncherDiscovery::dataRoot())) {
        const QString launcher = NightlyRuntime::launcherPath(LauncherDiscovery::dataRoot() + "/runtimes/" + id);
        const QString why = NightlyRuntime::error(launcher);
        if (why.isEmpty() || runtimeChoices->findData(launcher) >= 0) continue;
        runtimeChoices->addItem(label(launcher) + " (not usable)", launcher);
        auto *item = qobject_cast<QStandardItemModel *>(runtimeChoices->model())->item(runtimeChoices->count() - 1);
        item->setEnabled(false);
        item->setToolTip(why);
    }
    const QString current = darling->text();
    if (!current.isEmpty() && runtimeChoices->findData(current) < 0) {
        const bool usable = NightlyRuntime::error(current).isEmpty() && QFileInfo(current).isExecutable();
        runtimeChoices->addItem(label(current) + (usable ? "" : " (not usable)"), current);
        runtimeChoices->setItemData(runtimeChoices->count() - 1, runtimeRoot->text(), Qt::UserRole + 1);
    }
    runtimeChoices->setCurrentIndex(runtimeChoices->findData(current));
}
bool Window::showPrefixUpdate(const QString &launcher, const QString &path) {
    const auto update = NightlyRuntime::prefixUpdate(launcher, path);
    if (!update.needed()) return false;
    LauncherLog::write("app", update.message(path));
    auto *box = new QMessageBox(QMessageBox::Warning, "Prefix needs update", update.message(path), QMessageBox::Ok, this);
    box->setObjectName("prefixNeedsUpdate"); box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose); box->open();
    return true;
}
void Window::selectRuntime(const QString &launcher, const QString &installRoot) {
    if (launcher == darling->text()) return;
    if (activeProcesses > 0 || importRunning || maintenanceRunning) { statusBar()->showMessage("Finish imports and stop this prefix’s processes before switching the Darling runtime."); updateRuntimeChoices(); return; }
    const QString nightly = NightlyRuntime::id(launcher), dataRoot = LauncherDiscovery::dataRoot();
    QString target = prefix->text();
    if (!nightly.isEmpty()) target = NightlyRuntime::sharedPrefix();
    // Leaving a nightly also leaves its prefix.
    else if (target == NightlyRuntime::sharedPrefix()) target = LauncherDiscovery::managedPrefix(dataRoot);
    if (!QDir().mkpath(target)) { updateRuntimeChoices(); QMessageBox::warning(this, "Prefix", "Cannot create " + target); return; }
    const auto publish = [this, launcher, installRoot, target] {
        prefix->setText(target); darling->setText(launcher); runtimeRoot->setText(installRoot);
        NightlyRuntime::saveSelection(launcher, installRoot, target);
        LauncherLog::write("app", "selected Darling " + launcher + " with prefix " + target);
        if (setupBanner) setupBanner->hide();
        load(); importQueued();
    };
    // A prefix that needs an update keeps the new choice, for the update to act on; nothing is started.
    if (nightly.isEmpty() || NightlyRuntime::prefixUpdate(launcher, target).needed()) { publish(); showPrefixUpdate(launcher, target); return; }
    updateRuntimeChoices(); // the selection stays as it was until the nightly has initialized its prefix
    startPrefixInit(launcher, installRoot, target, publish);
}
void Window::startPrefixInit(const QString &launcher, const QString &installRoot, const QString &path, std::function<void()> ready) {
    if (prefixInit && prefixInit->isRunning()) { statusBar()->showMessage("A prefix is already being initialized."); return; }
    delete findChild<QDialog *>("prefixInit");
    auto *dialog = new QDialog(this); dialog->setObjectName("prefixInit"); dialog->setWindowTitle("Initialize prefix"); dialog->resize(560, 240);
    auto *layout = new QVBoxLayout(dialog);
    auto *status = new QLabel; status->setObjectName("prefixInitStatus"); status->setWordWrap(true); status->setTextFormat(Qt::PlainText); status->setTextInteractionFlags(Qt::TextSelectableByMouse); layout->addWidget(status);
    auto *button = new QPushButton("Cancel"); button->setObjectName("prefixInitCancel"); layout->addWidget(button);
    auto *task = new PrefixInit({launcher, installRoot, path}, this);
    prefixInit = task;
    connect(button, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(dialog, &QDialog::rejected, task, &PrefixInit::cancel);
    connect(task, &PrefixInit::progress, status, &QLabel::setText);
    connect(task, &PrefixInit::checking, this, [this, status](const QString &text) { status->setText(text); setBusy(true, text); });
    connect(task, &PrefixInit::finished, this, [this, task, status, button, ready](bool ok, const QString &message) {
        --activeProcesses;
        status->setText(message); button->setText("Close");
        LauncherLog::write("runtime-setup", message);
        setBusy(activeProcesses > 0, message.section('\n', 0, 0));
        task->deleteLater();
        if (ok) ready();
    });
    ++activeProcesses;
    setBusy(true, "Initializing the prefix " + path);
    dialog->show();
    task->start();
}
void Window::load() {
    updateRuntimeChoices();
    updatePrefixChoices();
    entries.clear(); chains.clear();
    auto catalog = LauncherCore::loadCatalog(prefix->text());
    for (const auto &item : catalog.value("apps").toArray()) {
        auto obj = item.toObject(); AppEntry entry{obj.value("name").toString(), obj.value("bundle").toString(), obj.value("executable").toString(), obj.value("source").toString()};
        entry.blocked = LauncherCore::blockedReason(obj);
        entry.fromStore = obj.value("origin").toString() == "app-store" || entries.value(entry.relativeBundle).fromStore;
        if (entry.blocked.isEmpty()) entry.blocked = entries.value(entry.relativeBundle).blocked; // any record of a bundle blocks it
        if (!entry.relativeBundle.isEmpty()) { entries.insert(entry.relativeBundle, entry); chains.insert(entry.relativeBundle, obj.value("chain").toArray()); }
    }
    // A popup opened before, maybe for another app of this bundle, could hand a blocked one to an agent.
    for (const QString &key : recoveryDialogs.keys())
        if (!entries.value(key).blocked.isEmpty()) closeRecovery(key);
    QList<AppPreview> previews;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        auto preview = LauncherCore::appPreview(prefix->text(), it.key());
        if (preview.relativeBundle.isEmpty()) preview = {it.key(), it.value().name, {}, 0};
        previews << preview;
    }
    apps->showPreviews(previews); showQueuedImports();
    QStringList imported; for (const auto &entry : entries) imported << entry.sourceRelative;
    available->setImportedBundles(imported);
    for (const auto &key : entries.keys()) {
        apps->setActivity(key, failedApps.contains(key) ? AppBrowser::State::Failed : runningApps.contains(key) ? AppBrowser::State::Running : AppBrowser::State::Ready);
    }
    updateContribution();
}
QString Window::selectedKey() const { return apps->currentItem() ? apps->currentItem()->data(Qt::UserRole).toString() : QString(); }
bool Window::confirmLaunch(const QString &key, bool failed) {
    auto saved = LauncherTroubleshooting::recoveryChoices();
    if (!saved.remember) {
        LaunchChoicesDialog choices(entries.value(key).name, hasMountedSource(), this, failed);
        choices.setSourceAvailability(hasMountedSource(), hasPossibleMacOSSource());
        connect(&choices, &LaunchChoicesDialog::mountRequested, this, [this] { findChild<QPushButton *>("Mount macOS source…")->click(); });
        connect(volume, &QLineEdit::textChanged, &choices, [this, &choices] { choices.setSourceAvailability(hasMountedSource(), hasPossibleMacOSSource()); });
        if (choices.exec() != QDialog::Accepted) return false;
        saved = choices.choices(); LauncherTroubleshooting::saveRecoveryChoices(saved);
    }
    launchChoices[key] = saved;
    if (!failed) recoveryActions[key].clear();
    if (failed || saved.remember) recoveryReady.insert(key); else recoveryReady.remove(key);
    return true;
}
void Window::launch(const QString &key, bool retry) {
    if (!entries.contains(key)) return;
    // Before anything else: no questions, no failure mark, so no recovery and no fix agent.
    if (const AppEntry app = entries.value(key); !app.blocked.isEmpty()) {
        const QString message = app.name + " cannot be started. " + app.blocked;
        LauncherLog::write("launch", message);
        statusBar()->showMessage(message);
        auto *box = new QMessageBox(QMessageBox::Information, "Cannot start", message, QMessageBox::Ok, this);
        box->setObjectName("blockedApp"); box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose); box->open();
        return;
    }
    // an import (or the stop before it) is writing the prefix, or about to
    if (importRunning) { statusBar()->showMessage("Wait for the import to finish before launching."); return; }
    if (runningApps.contains(key)) { setBusy(true, "This app already has a running launch process."); return; }
    if (!retry && !confirmLaunch(key)) return;
    if (!retry) {
        failurePreferencesShown.remove(key);
        if (!LauncherTroubleshooting::recoveryChoices().remember) recoveryReady.remove(key);
    }
    pending.remove(key);
    const AppEntry app = entries.value(key);
    outputs[key].clear(); diagnosed.remove(key); recoveryOutcomes.remove(key);
    failedApps.remove(key); apps->setActivity(key, AppBrowser::State::Launching);
    updateContribution();
    runCommand(app.name, {"exec", "/" + app.relativeBundle + "/Contents/MacOS/" + app.executable}, key);
}
void Window::runCommand(const QString &label, const QStringList &args, const QString &key) {
    if (importRunning && args != QStringList{"shutdown"}) { statusBar()->showMessage("Wait for the import to finish before running " + label + "."); return; }
    auto invalid = [this, label, key](const QString &error) {
        LauncherLog::write("launch", label + " not started: " + error);
        if (!key.isEmpty()) { outputs[key] = error; failedApps.insert(key); apps->setActivity(key, AppBrowser::State::Failed); apps->setStatus(key, "Failed to start"); updateContribution(); }
        setBusy(activeProcesses > 0, error); QMessageBox::warning(this, label, error);
        if (!key.isEmpty()) recoverFailure(key);
    };
    if (const QString broken = NightlyRuntime::error(darling->text()); !broken.isEmpty()) { invalid(broken); return; }
    if (!QFileInfo(darling->text()).isExecutable()) { invalid("Select an executable Darling host launcher."); return; }
    QString p = prefix->text();
    if (!QDir::isAbsolutePath(p) || !QFileInfo(p).isDir()) { invalid("Select an existing prefix directory."); return; }
    if (!runtimeRoot->text().isEmpty() && (!QDir::isAbsolutePath(runtimeRoot->text()) || !QFileInfo(runtimeRoot->text()).isDir())) { invalid("Select a valid runtime install root."); return; }
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // the dyld cache goes to the user's app launch (it has a key) when the app runs as arm64e, never to maintenance runs
    QString envError, envNote; const AppEntry launched = entries.value(key);
    if (!LaunchEnv::forRun(key.isEmpty() ? LaunchEnv::RunKind::Maintenance : LaunchEnv::RunKind::App, &env, p, DyldCacheStore::configuredRoot(),
                           launched.relativeBundle + "/Contents/MacOS/" + launched.executable, &envError, &envNote)) { invalid(envError); return; }
    if (!envNote.isEmpty()) { LauncherLog::write("launch", label + ": " + envNote); if (!key.isEmpty()) outputs[key] += envNote + "\n"; }
    const QString launcher = darling->text();
    const bool stop = args.value(0) == "shutdown"; // a broken or outdated setup must not keep the user from stopping it
    if (!LaunchEnv::useRuntime(stop ? LaunchEnv::Purpose::Stop : LaunchEnv::Purpose::Start, &env, launcher, runtimeRoot->text(), p, &envError)) { invalid(envError); return; }
    const auto start = [this, label, args, key, p, env, launcher](std::unique_ptr<PrefixGate::Start> gate) {
        auto *process = new QProcess(this);
        process->setProcessEnvironment(env); process->setProcessChannelMode(QProcess::MergedChannels);
        gate.release()->follow(process); // before the handlers below, so they find the lock dropped when the process ends
        ++activeProcesses;
        if (!key.isEmpty()) runningApps.insert(key);
        setBusy(true, "Running " + label);
        connect(process, &QProcess::started, this, [this, key, p] { if (!key.isEmpty() && prefix->text() == p) apps->setActivity(key, AppBrowser::State::Running); });
        connect(process, &QProcess::readyReadStandardOutput, this, [this, process, key, p, label] {
            QString text = QString::fromLocal8Bit(process->readAllStandardOutput()); LauncherLog::write("launch:" + label, text);
            if (!key.isEmpty() && prefix->text() == p) { outputs[key] += text; diagnoseOutput(key); updateRecovery(key); }
        });
        const bool fromStore = entries.value(key).fromStore;
        connect(process, &QProcess::finished, this, [this, process, key, label, p, fromStore](int code, QProcess::ExitStatus exit) {
            const bool success = code == 0 && exit == QProcess::NormalExit;
            // A missing receipt is not a failure to repair: no failure mark, so no recovery and no fix agent.
            const bool noReceipt = fromStore && exit == QProcess::NormalExit && code == kNoReceiptStatus;
            const int signalNumber = exit == QProcess::CrashExit ? code : code > 128 && !noReceipt ? code - 128 : 0;
            const QString signalName = signalNumber > 0 ? QString::fromLocal8Bit(strsignal(signalNumber)) : QString();
            if (!key.isEmpty()) exitInfo.insert(key, QJsonObject{{"exitCode", code}, {"crashed", exit == QProcess::CrashExit}, {"signal", signalNumber}, {"signalName", signalName}});
            LauncherLog::write("launch", label + (exit == QProcess::NormalExit ? " exited with status " + QString::number(code) : QString(" crashed")) + (signalNumber > 0 ? " (" + signalName + "; the guest process was killed by a signal, see `coredumpctl list` for a core dump)" : QString()));
            --activeProcesses;
            runningApps.remove(key);
            setBusy(activeProcesses > 0, label + " exited with status " + QString::number(code));
            if (!key.isEmpty() && prefix->text() == p) {
                outputs[key] += QString::fromLocal8Bit(process->readAllStandardOutput());
                MissingSymbol missing = LauncherCore::diagnose(outputs.value(key));

                if (noReceipt) {
                    failedApps.remove(key); pending.remove(key); closeRecovery(key);
                    apps->setActivity(key, AppBrowser::State::Exited);
                    apps->setStatus(key, "No App Store receipt");
                    const QString text = noReceiptText(label);
                    LauncherLog::write("launch", text);
                    statusBar()->showMessage(text);
                    auto *box = new QMessageBox(QMessageBox::Information, "No App Store receipt", text, QMessageBox::Ok, this);
                    box->setObjectName("noReceipt"); box->setTextFormat(Qt::PlainText); box->setAttribute(Qt::WA_DeleteOnClose); box->open();
                } else if (missing.valid() && !success) {
                    diagnoseOutput(key, true);
                } else {
                    apps->setActivity(key, success ? AppBrowser::State::Exited : AppBrowser::State::Failed);
                    apps->setStatus(key, success ? "Exited successfully" : "Exited " + QString::number(code));
                    if (!success) failedApps.insert(key);
                    if (success && !chains.value(key).isEmpty())
                        setBusy(activeProcesses > 0, label + " succeeded after importing macOS libraries. Review the dependency popup to help Darling.");
                }
            }
            updateContribution(); updateRecovery(key, apps->status(key));
            if (!key.isEmpty() && prefix->text() == p && !success && !noReceipt) recoverFailure(key);
            process->deleteLater();
        });
        connect(process, &QProcess::errorOccurred, this, [this, process, label, key, p](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) { LauncherLog::write("launch", label + " failed to start: " + process->errorString()); --activeProcesses; runningApps.remove(key); if (!key.isEmpty() && prefix->text() == p) { outputs[key] += process->errorString(); failedApps.insert(key); apps->setActivity(key, AppBrowser::State::Failed); apps->setStatus(key, "Failed to start"); } setBusy(activeProcesses > 0, label + ": " + process->errorString()); updateContribution(); if (!key.isEmpty() && prefix->text() == p) recoverFailure(key); process->deleteLater(); }
        });
        LauncherLog::write("launch", label + ": " + launcher + " " + args.join(' ') + " (prefix " + p + ", runtime " + runtimeRoot->text() + ")");
        process->start(launcher, args);
    };
    if (stop) { ++stopRequests; start(std::make_unique<PrefixGate::Start>()); return; }
    // A nightly's files are checked in a worker first. Until then the start counts as running, so that the app cannot be
    // launched twice and the prefix and runtime cannot be switched.
    const QString nightly = NightlyRuntime::id(launcher), root = runtimeRoot->text();
    if (!nightly.isEmpty()) {
        ++activeProcesses;
        if (!key.isEmpty()) { runningApps.insert(key); apps->setStatus(key, "Checking the runtime…"); }
        setBusy(true, "Checking the files of " + nightly + " before running " + label + "…");
    }
    NightlyRuntime::beforeStartAsync(launcher, p, env, this,
                                     [this, label, key, p, launcher, root, nightly, invalid, start, stops = stopRequests](std::unique_ptr<PrefixGate::Start> gate, const QString &error) {
        if (!nightly.isEmpty()) {
            --activeProcesses;
            runningApps.remove(key);
            if (!key.isEmpty() && prefix->text() == p) apps->setActivity(key, AppBrowser::State::Launching); // no longer "Checking"
        }
        // What the user did meanwhile wins over the click that asked for this.
        const QString dropped = closed ? "the launcher was closed" : stops != stopRequests ? "the prefix was stopped"
            : prefix->text() != p || darling->text() != launcher || runtimeRoot->text() != root ? "the prefix or runtime changed"
            : importRunning ? "an import began" : "";
        if (!dropped.isEmpty()) {
            LauncherLog::write("launch", label + " not started: " + dropped);
            if (!key.isEmpty() && prefix->text() == p) apps->setActivity(key, AppBrowser::State::Ready);
            setBusy(activeProcesses > 0, label + " not started: " + dropped + ".");
            updateContribution();
        } else if (!gate) {
            invalid(error);
        } else {
            start(std::move(gate));
        }
    });
}

void Window::diagnoseOutput(const QString &key, bool ended) {
    if (pending.contains(key)) return;
    const QString all = outputs.value(key);
    const qsizetype from = ended ? 0 : diagnosed.value(key), end = ended ? all.size() : all.lastIndexOf('\n') + 1;
    if (end <= from) return;
    const auto missing = LauncherCore::diagnose(all.mid(from, end - from));
    if (!missing.valid()) {
        qsizetype keep = end; // a report spans three lines: look at the last two again with what follows
        for (int i = 0; i < 2; ++i) keep = keep >= 2 ? all.lastIndexOf('\n', keep - 2) + 1 : 0;
        diagnosed.insert(key, keep);
        return;
    }
    pending.insert(key, missing);
    failedApps.insert(key); apps->setActivity(key, AppBrowser::State::Failed); apps->setStatus(key, missing.missingLibrary ? "Needs " + QFileInfo(missing.expectedIn).fileName() : "Missing " + missing.symbol);
    setBusy(activeProcesses > 0, "Launch needs a dependency. Choose recovery actions in the popup.");
    updateContribution();
    recoverFailure(key);
}

void Window::recoverFailure(const QString &key) {
    if (!entries.contains(key)) return;
    if (failurePreferencesShown.contains(key)) {
        QTimer::singleShot(0, this, [this, key] { if (failedApps.contains(key) && recoveryReady.contains(key)) showRecovery(key); });
        return;
    }
    failurePreferencesShown.insert(key);
    const QString destination = prefix->text();
    QTimer::singleShot(0, this, [this, key, destination] {
        if (prefix->text() != destination || !failedApps.contains(key)) return;
        if (!confirmLaunch(key, true)) return;
        if (prefix->text() == destination && failedApps.contains(key)) showRecovery(key);
    });
}

void Window::discoverMacPartitions() {
    if (partitionDiscovery && partitionDiscovery->state() != QProcess::NotRunning) return;
    const QString tool = QStandardPaths::findExecutable("lsblk"); if (tool.isEmpty()) return;
    if (!partitionDiscovery) {
        partitionDiscovery = new QProcess(this);
        connect(partitionDiscovery, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
            QString error;
            const auto partitions = LauncherMount::parsePartitions(partitionDiscovery->readAllStandardOutput(), &error);
            if (code != 0 || exit != QProcess::NormalExit || !error.isEmpty()) return;
            macPartitionsPossible = !partitions.isEmpty();
            for (auto *dialog : findChildren<LaunchChoicesDialog *>()) dialog->setSourceAvailability(hasMountedSource(), hasPossibleMacOSSource());
            for (const auto &key : recoveryDialogs.keys()) updateRecovery(key);
        });
    }
    partitionDiscovery->start(tool, {"--json", "--output", "NAME,PATH,TYPE,SUBSYSTEMS,FSTYPE,LABEL,MOUNTPOINTS"});
    QTimer::singleShot(5000, partitionDiscovery, [this] { if (partitionDiscovery->state() != QProcess::NotRunning) partitionDiscovery->kill(); });
}
bool Window::hasPossibleMacOSSource() const {
    if (macPartitionsPossible) return true;
    for (const auto &candidate : LauncherSources::candidates(mountProvider())) if (candidate.usable()) return true;
    return false;
}

bool Window::hasMountedSource() const {
    const QString selected = QFileInfo(volume->text()).canonicalFilePath();
    if (selected.isEmpty()) return false;
    for (const auto &candidate : LauncherSources::candidates(mountProvider()))
        if (candidate.usable() && QFileInfo(candidate.root).canonicalFilePath() == selected) return true;
    return false;
}
QJsonObject Window::diagnostic(const QString &key) const {
    const auto app = entries.value(key); const auto missing = pending.value(key);
    return QJsonObject{{"app", app.name}, {"bundle", key}, {"origin", app.fromStore ? "app-store" : ""}, {"executable", app.executable}, {"sourceBundle", app.sourceRelative}, {"prefix", prefix->text()}, {"sourceVolume", volume->text()}, {"sourceMounted", hasMountedSource()}, {"sourceAvailable", hasPossibleMacOSSource()}, {"launcher", darling->text()}, {"runtime", runtimeRoot->text()}, {"loaderOutput", outputs.value(key)}, {"exit", exitInfo.value(key)}, {"dependencyChain", chains.value(key)}, {"missingLibrary", missing.expectedIn}, {"missingSymbol", missing.symbol}};
}
void Window::updateRecovery(const QString &key, const QString &result) {
    auto *dialog = recoveryDialogs.value(key).data(); if (!dialog || !entries.contains(key)) return;
    const auto missing = pending.value(key);
    const bool running = runningApps.contains(key);
    const bool source = hasMountedSource();
    if (!result.isEmpty()) recoveryOutcomes[key] = result;
    QString outcome = recoveryOutcomes.value(key);
    if (!chains.value(key).isEmpty()) outcome = "Copied macOS libraries into this private prefix and recorded their source and loader provenance. " + (outcome.isEmpty() ? apps->status(key) : outcome) + ". A local workaround helps reproduce the missing functionality; a source fix remains separate.";
    dialog->updateDiagnostic(diagnostic(key), missing.valid() && source && !running && !importRunning, running, outcome);
    QTimer::singleShot(0, this, [this, key] { dispatchRecovery(key); });
}
void Window::dispatchRecovery(const QString &key) {
    auto *dialog = recoveryDialogs.value(key).data();
    if (!dialog || !failedApps.contains(key) || !recoveryReady.contains(key)) return;
    const auto preferences = launchChoices.value(key); auto &done = recoveryActions[key];
    const QString library = "import:" + pending.value(key).expectedIn;
    const bool copy = pending.value(key).valid() && preferences.importLibrary && !done.contains(library) && hasMountedSource() && !runningApps.contains(key) && !importRunning;
    const bool report = preferences.report && !done.contains("report");
    const QString aiSession = "ai:" + (pending.value(key).valid() ? pending.value(key).expectedIn : QString("launch"));
    const bool ai = preferences.ai && !done.contains(aiSession);
    if (copy) done.insert(library); if (report) done.insert("report"); if (ai) done.insert(aiSession);
    if (copy || report || ai) dialog->chooseActions(copy, report, ai, preferences.agent);
}
void Window::closeRecovery(const QString &key) {
    const QPointer<TroubleshootingDialog> dialog = recoveryDialogs.take(key);
    if (!dialog) return;
    dialog->setEnabled(false); // it stays so when it refuses to close while it submits an issue
    dialog->close();
}
void Window::showRecovery(const QString &key) {
    // The popup can start the app (fix verification, agents): never for a blocked one.
    if (!entries.contains(key) || !entries.value(key).blocked.isEmpty()) return;
    auto *dialog = recoveryDialogs.value(key).data();
    if (!dialog) {
        dialog = new TroubleshootingDialog(diagnostic(key), this); dialog->setAttribute(Qt::WA_DeleteOnClose); recoveryDialogs[key] = dialog;
        const QString destination = prefix->text();
        connect(dialog, &TroubleshootingDialog::actionsChosen, this, [this, key](bool copy, bool report, bool ai, const QString &agent) {
            auto &choices = launchChoices[key]; choices.importLibrary = copy; choices.report = report; choices.ai = ai; choices.agent = agent;
            recoveryReady.insert(key);
            if (copy) recoveryActions[key].insert("import:" + pending.value(key).expectedIn);
            if (report) recoveryActions[key].insert("report");
            if (ai) recoveryActions[key].insert("ai:" + pending.value(key).expectedIn);
        });
        connect(dialog, &TroubleshootingDialog::fixDropped, this, [this, key](const QString &library) {
            recoveryActions[key].remove("ai:" + library); if (library.isEmpty()) recoveryActions[key].remove("ai:launch");
        });
        connect(dialog, &TroubleshootingDialog::importRequested, this, [this, key, destination] { if (hasMountedSource()) importDependency(key, volume->text(), destination); });
        connect(dialog, &TroubleshootingDialog::mountRequested, this, [this] {
            for (auto *button : findChildren<QPushButton *>()) if (button->text() == "Mount macOS source…") { button->click(); break; }
        });
        connect(dialog, &TroubleshootingDialog::stopRequested, this, [this, destination] { if (prefix->text() == destination) runCommand("Stop prefix", {"shutdown"}); });
    }
    updateRecovery(key); dialog->show(); dialog->raise();
}
bool Window::eventFilter(QObject *watched, QEvent *event) {
    const bool onList = watched == apps->viewport(), onButton = watched == troubleshoot;
    if ((onList || onButton) && (event->type() == QEvent::MouseMove || event->type() == QEvent::Leave || event->type() == QEvent::Enter)) {
        QPoint position = apps->viewport()->mapFromGlobal(QCursor::pos());
        if (event->type() == QEvent::MouseMove) position = static_cast<QMouseEvent *>(event)->position().toPoint() + (onButton ? troubleshoot->pos() : QPoint());
        const QModelIndex index = apps->indexAt(position);
        const QString key = index.isValid() ? index.data(Qt::UserRole).toString() : QString();
        if (!key.isEmpty() && failedApps.contains(key) && apps->viewport()->rect().contains(position)) {
            hoverKey = key; const QRect cell = apps->visualRect(index);
            troubleshoot->move(apps->viewMode() == QListView::ListMode ? QPoint(cell.right() - apps->statusColumnWidth() + (apps->statusColumnWidth() - troubleshoot->width()) / 2, cell.center().y() - troubleshoot->height() / 2) : QPoint(cell.right() - troubleshoot->width() - 2, cell.top() + 2));
            troubleshoot->show(); troubleshoot->raise();
        } else if (!(onButton && event->type() != QEvent::Leave) && !troubleshoot->underMouse()) { hoverKey.clear(); troubleshoot->hide(); }
    }
    return QMainWindow::eventFilter(watched, event);
}
void Window::openTroubleshooting() {
    if (!hoverKey.isEmpty()) for (int row = 0; row < apps->count(); ++row) if (apps->item(row)->data(Qt::UserRole).toString() == hoverKey) { apps->setCurrentRow(row); break; }
    const QString key = selectedKey();
    if (!entries.contains(key) || (!failedApps.contains(key) && chains.value(key).isEmpty())) return;
    showRecovery(key);
}

void Window::closeEvent(QCloseEvent *event) {
    if (prefixDialog && prefixDialog->isBusy()) { statusBar()->showMessage("Darling is cloning or building; the launcher continues in the background."); hide(); event->ignore(); return; }
    for (auto *dialog : findChildren<QDialog *>("issueApprovalDialog"))
        for (auto *process : dialog->findChildren<QProcess *>()) if (process->state() != QProcess::NotRunning) { statusBar()->showMessage("Wait for the approved issue submission to finish before closing."); event->ignore(); return; }
    for (auto *job : findChildren<BackgroundFix *>()) if (job->isRunning()) { statusBar()->showMessage("A source-fix agent is running. Finish it or use Settings → Stop background agents before closing."); event->ignore(); return; }
    for (auto *panel : findChildren<FixVerifyPanel *>()) if (panel->isRunning()) { statusBar()->showMessage("A fix is being verified. Finish or stop it before closing."); event->ignore(); return; }
    for (auto *pr : findChildren<DraftPrDialog *>()) if (pr->isBusy()) { statusBar()->showMessage("A draft PR is being prepared or sent. Wait until it is finished."); event->ignore(); return; }
    if (prefixInit && prefixInit->isRunning()) { prefixInit->cancel(); statusBar()->showMessage("Cancelling the prefix initialization; close again once it has finished."); event->ignore(); return; }
    if (appStoreDialog && !appStoreDialog->close()) { event->ignore(); return; } // asks to cancel what it runs
    if (importRunning) { statusBar()->showMessage("Finish the current import and catalog update before closing the launcher."); event->ignore(); return; }
    if (mountDialog && mountDialog->isMounting()) {
        statusBar()->showMessage("Complete or dismiss the authentication prompt before closing the launcher.");
        event->ignore(); return;
    }
    QSettings settings("cristim", "darling-launcher");
    settings.setValue("windowGeometry", saveGeometry()); settings.setValue("splitterState", browserSplitter->saveState());
    settings.setValue("volume", volume->text()); settings.setValue("prefix", prefix->text()); settings.setValue("darling", darling->text()); settings.setValue("runtimeRoot", runtimeRoot->text());
    closed = true;
    QMainWindow::closeEvent(event);
}
