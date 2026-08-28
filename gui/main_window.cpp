#include "gui/main_window.h"

#include "gui/add_dialog.h"
#include "gui/app_icon.h"
#include "gui/daemon_link.h"
#include "gui/download_window.h"
#include "gui/notifier.h"
#include "gui/progress_delegate.h"
#include "gui/settings.h"
#include "gui/settings_dialog.h"
#include "gui/task_model.h"
#include "gui/tray_icon.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QSplitter>
#include <QStatusBar>
#include <QTableView>
#include <QToolBar>
#include <QTreeWidget>
#include <QUrl>

#include <algorithm>

namespace siphon::gui {
namespace {

// The sidebar rows carry their category in this role rather than being matched
// by their label, which would break the moment anything is translated.
constexpr int kCategoryRole = Qt::UserRole + 1;

QTreeWidgetItem* makeItem(const QString& text, Category category,
                          const QString& iconName) {
    auto* item = new QTreeWidgetItem({text});
    item->setData(0, kCategoryRole, int(category));
    const QIcon icon = QIcon::fromTheme(iconName);
    if (!icon.isNull()) item->setIcon(0, icon);
    return item;
}

}  // namespace

MainWindow::MainWindow(DaemonLink* link, TaskModel* model, Notifier* notifier,
                       TrayIcon* tray, QWidget* parent)
    : QMainWindow(parent), m_link(link), m_model(model), m_notifier(notifier),
      m_tray(tray) {
    setWindowTitle(QStringLiteral("siphon"));
    setWindowIcon(appIcon());

    m_filter = new CategoryFilter(this);
    m_filter->setSourceModel(m_model);

    buildActions();
    buildSidebar();
    buildTable();

    auto* splitter = new QSplitter(Qt::Horizontal, this);
    splitter->addWidget(m_sidebar);
    splitter->addWidget(m_table);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({190, 700});
    setCentralWidget(splitter);

    m_connectionLabel = new QLabel(this);
    m_rateLabel = new QLabel(this);
    // Margins on both ends: a permanent widget sits flush against the window
    // edge otherwise and its last character is clipped by the resize grip.
    m_connectionLabel->setContentsMargins(6, 0, 0, 0);
    m_rateLabel->setContentsMargins(0, 0, 8, 0);
    statusBar()->addWidget(m_connectionLabel, 1);
    statusBar()->addPermanentWidget(m_rateLabel);
    statusBar()->setSizeGripEnabled(false);

    connect(m_model, &TaskModel::aggregateChanged, this, &MainWindow::updateStatusBar);
    connect(m_model, &TaskModel::aggregateChanged, this,
            &MainWindow::refreshDownloadWindows);
    connect(m_model, &TaskModel::taskCompleted, this, &MainWindow::onTaskCompleted);
    connect(m_model, &TaskModel::taskFailed, this, &MainWindow::onTaskFailed);

    connect(m_link, &DaemonLink::connected, this, [this] {
        m_connectionLabel->setText(tr("Connected to siphond"));
        updateStatusBar();
    });
    connect(m_link, &DaemonLink::disconnected, this, [this](const QString& why) {
        m_connectionLabel->setText(tr("siphond is not running — %1").arg(why));
    });
    connect(m_link, &DaemonLink::versionMismatch, this, [this](const QString& text) {
        statusBar()->showMessage(text, 15000);
    });
    connect(m_link, &DaemonLink::failed, this, [this](const QString& what) {
        statusBar()->showMessage(what, 8000);
    });
    connect(m_link, &DaemonLink::taskStateChanged, this,
            &MainWindow::onTaskStateChanged);
    // Somebody else removed them -- `siphon clear` from a shell, or Clear all
    // in the extension popup. Without this the rows stayed until the next full
    // refresh, which for a window that is only being watched never comes.
    connect(m_link, &DaemonLink::tasksRemoved, this, [this](const QVector<int>& ids) {
        for (int id : m_model->removeTasks(ids)) {
            // Its progress window is about a task that no longer exists.
            if (DownloadWindow* window = m_windows.take(id)) window->close();
        }
        updateActionStates();
        updateStatusBar();
    });
    // The rules can change from under this window -- `siphon config` from a
    // shell reaches the same daemon -- so the headings and the grouping follow
    // the daemon rather than only whatever this window last set.
    connect(m_link, &DaemonLink::categoryRulesChanged, this, [this] {
        m_model->setCategoryRules(m_link->categoryRules());
        relabelCategories();
    });

    const QByteArray geometry = settings::mainWindowGeometry();
    if (!geometry.isEmpty()) restoreGeometry(geometry);
    else resize(1000, 600);

    updateActionStates();
    updateStatusBar();
}

MainWindow::~MainWindow() = default;

void MainWindow::buildActions() {
    auto themed = [](const QString& name, QStyle::StandardPixmap fallback) {
        const QIcon icon = QIcon::fromTheme(name);
        return icon.isNull() ? QApplication::style()->standardIcon(fallback) : icon;
    };

    m_addAction = new QAction(themed(QStringLiteral("list-add"), QStyle::SP_FileIcon),
                              tr("Add URL"), this);
    m_addAction->setShortcut(QKeySequence::New);
    m_resumeAction = new QAction(
        themed(QStringLiteral("media-playback-start"), QStyle::SP_MediaPlay),
        tr("Resume"), this);
    m_pauseAction = new QAction(
        themed(QStringLiteral("media-playback-pause"), QStyle::SP_MediaPause),
        tr("Pause"), this);
    m_cancelAction = new QAction(
        themed(QStringLiteral("media-playback-stop"), QStyle::SP_MediaStop),
        tr("Cancel"), this);
    m_removeAction = new QAction(
        themed(QStringLiteral("edit-delete"), QStyle::SP_TrashIcon),
        tr("Remove from list"), this);
    m_removeAction->setShortcut(QKeySequence::Delete);
    m_openAction = new QAction(tr("Open"), this);
    m_folderAction = new QAction(tr("Open containing folder"), this);
    m_copyUrlAction = new QAction(tr("Copy address"), this);
    m_settingsAction = new QAction(
        themed(QStringLiteral("configure"), QStyle::SP_FileDialogDetailedView),
        tr("Settings"), this);

    connect(m_addAction, &QAction::triggered, this, &MainWindow::addUrl);
    connect(m_settingsAction, &QAction::triggered, this, &MainWindow::openSettings);
    connect(m_resumeAction, &QAction::triggered, this, [this] {
        for (int id : selectedTaskIds()) m_link->resume(id);
    });
    connect(m_pauseAction, &QAction::triggered, this, [this] {
        for (int id : selectedTaskIds()) m_link->pause(id);
    });
    connect(m_cancelAction, &QAction::triggered, this, [this] {
        for (int id : selectedTaskIds()) m_link->cancel(id);
    });
    connect(m_removeAction, &QAction::triggered, this, [this] {
        const QVector<int> ids = selectedTaskIds();
        if (ids.isEmpty()) return;
        // Only what is on disk is worth warning about. Removing a finished
        // task's row is not destructive and asking every time would train people
        // to click through the one case that is.
        bool anyPartial = false;
        for (int id : ids) {
            const TaskInfo* t = m_model->find(id);
            if (t && !t->finished() && t->downloaded > 0) anyPartial = true;
        }
        if (anyPartial) {
            const auto answer = QMessageBox::question(
                this, tr("Remove downloads"),
                tr("Some of these are unfinished. Removing them from the list "
                   "leaves the partial files where they are, but siphon will "
                   "forget how to continue them.\n\nRemove anyway?"));
            if (answer != QMessageBox::Yes) return;
        }
        for (int id : ids) m_link->remove(id);
    });
    connect(m_openAction, &QAction::triggered, this, [this] {
        for (int id : selectedTaskIds()) {
            const TaskInfo* t = m_model->find(id);
            if (t && !t->path.isEmpty())
                QDesktopServices::openUrl(QUrl::fromLocalFile(t->path));
        }
    });
    connect(m_folderAction, &QAction::triggered, this, [this] {
        const QVector<int> ids = selectedTaskIds();
        if (ids.isEmpty()) return;
        const TaskInfo* t = m_model->find(ids.first());
        if (t && !t->path.isEmpty())
            QDesktopServices::openUrl(
                QUrl::fromLocalFile(QFileInfo(t->path).absolutePath()));
    });
    connect(m_copyUrlAction, &QAction::triggered, this, [this] {
        QStringList urls;
        for (int id : selectedTaskIds())
            if (const TaskInfo* t = m_model->find(id)) urls << t->url;
        if (!urls.isEmpty())
            QApplication::clipboard()->setText(urls.join(QLatin1Char('\n')));
    });

    auto* toolbar = addToolBar(tr("Main"));
    toolbar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toolbar->setMovable(false);
    toolbar->addAction(m_addAction);
    toolbar->addSeparator();
    toolbar->addAction(m_resumeAction);
    toolbar->addAction(m_pauseAction);
    toolbar->addAction(m_cancelAction);
    toolbar->addAction(m_removeAction);
    toolbar->addSeparator();
    toolbar->addAction(m_settingsAction);

    auto* fileMenu = menuBar()->addMenu(tr("&Downloads"));
    fileMenu->addAction(m_addAction);
    fileMenu->addSeparator();
    fileMenu->addAction(m_resumeAction);
    fileMenu->addAction(m_pauseAction);
    fileMenu->addAction(m_cancelAction);
    fileMenu->addAction(m_removeAction);
    fileMenu->addSeparator();
    auto* pauseAllAction = fileMenu->addAction(tr("Pause all"));
    auto* resumeAllAction = fileMenu->addAction(tr("Resume all"));
    connect(pauseAllAction, &QAction::triggered, this, &MainWindow::pauseAll);
    connect(resumeAllAction, &QAction::triggered, this, &MainWindow::resumeAll);
    fileMenu->addSeparator();
    auto* quitAction = fileMenu->addAction(tr("&Quit"));
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, [this] {
        m_reallyQuitting = true;
        close();
    });

    auto* toolsMenu = menuBar()->addMenu(tr("&Tools"));
    toolsMenu->addAction(m_settingsAction);

    auto* helpMenu = menuBar()->addMenu(tr("&Help"));
    connect(helpMenu->addAction(tr("About siphon")), &QAction::triggered, this, [this] {
        const QJsonObject info = m_link->daemonInfo();
        QMessageBox::about(
            this, tr("About siphon"),
            tr("<b>siphon</b> — a download manager with a Chrome bridge."
               "<p>Downloads live in <tt>siphond</tt>, not in this window: closing "
               "it does not stop anything.</p>"
               "<p>siphond %1 (build %2)<br>protocol %3, %4 features</p>")
                .arg(info.value("name").toString(tr("not connected")))
                .arg(info.value("build").toInt())
                .arg(info.value("protocol").toInt())
                .arg(info.value("features").toInt()));
    });
}

void MainWindow::buildSidebar() {
    m_sidebar = new QTreeWidget(this);
    m_sidebar->setHeaderHidden(true);
    m_sidebar->setRootIsDecorated(false);
    m_sidebar->setIndentation(12);

    auto* all = makeItem(tr("All downloads"), Category::All,
                         QStringLiteral("folder-download"));
    m_sidebar->addTopLevelItem(all);
    m_sidebar->addTopLevelItem(makeItem(tr("Downloading"), Category::Downloading,
                                        QStringLiteral("media-playback-start")));
    m_sidebar->addTopLevelItem(makeItem(tr("Paused"), Category::Paused,
                                        QStringLiteral("media-playback-pause")));
    m_sidebar->addTopLevelItem(makeItem(tr("Completed"), Category::Completed,
                                        QStringLiteral("dialog-ok")));
    m_sidebar->addTopLevelItem(makeItem(tr("Failed"), Category::Failed,
                                        QStringLiteral("dialog-error")));

    auto* categories = new QTreeWidgetItem({tr("Categories")});
    categories->setFlags(Qt::ItemIsEnabled);
    // The label is filled in by relabelCategories() from the daemon's folder
    // names, so a user who renamed Video to Films gets a row called Films rather
    // than a heading that disagrees with the directory the files are in.
    struct Row { FileCategory kind; Category filter; const char* icon; };
    static constexpr Row kRows[] = {
        {FileCategory::Compressed, Category::Compressed, "application-x-archive"},
        {FileCategory::Documents,  Category::Documents,  "x-office-document"},
        {FileCategory::Music,      Category::Music,      "audio-x-generic"},
        {FileCategory::Programs,   Category::Programs,   "application-x-executable"},
        {FileCategory::Video,      Category::Video,      "video-x-generic"},
    };
    for (const Row& row : kRows) {
        auto* item = makeItem(QString(), row.filter, QLatin1String(row.icon));
        m_categoryItems.insert(int(row.kind), item);
        categories->addChild(item);
    }
    m_sidebar->addTopLevelItem(categories);
    categories->setExpanded(true);
    relabelCategories();

    m_sidebar->setCurrentItem(all);
    connect(m_sidebar, &QTreeWidget::currentItemChanged, this,
            &MainWindow::onCategoryChanged);
}

void MainWindow::relabelCategories() {
    const CategoryRules& rules = m_link->categoryRules();
    for (auto it = m_categoryItems.cbegin(); it != m_categoryItems.cend(); ++it)
        it.value()->setText(0, categoryLabel(FileCategory(it.key()), rules));
}

void MainWindow::buildTable() {
    m_table = new QTableView(this);
    m_table->setModel(m_filter);
    m_table->setItemDelegate(new ProgressDelegate(m_table));
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setAlternatingRowColors(true);
    m_table->setSortingEnabled(true);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setDefaultSectionSize(28);
    m_table->horizontalHeader()->setStretchLastSection(false);
    m_table->horizontalHeader()->setSectionResizeMode(TaskModel::Name,
                                                      QHeaderView::Stretch);
    // Widths in pixels are a guess about a font we do not choose: at a larger
    // system font "Transfer rate" clips to "Iransfer rate" in its own header.
    // So take the wider of the intended width and what the header actually
    // needs, which Qt measures against the real font.
    const struct { int column, width; } columns[] = {
        {TaskModel::Size, 90},  {TaskModel::Progress, 150}, {TaskModel::Speed, 100},
        {TaskModel::Eta, 110},  {TaskModel::Status, 120},
    };
    for (const auto& [column, width] : columns)
        m_table->setColumnWidth(column,
                                std::max(width, m_table->horizontalHeader()->sectionSizeHint(column)));

    const QByteArray state = settings::tableState();
    if (!state.isEmpty()) m_table->horizontalHeader()->restoreState(state);

    connect(m_table, &QTableView::doubleClicked, this, &MainWindow::onDoubleClicked);
    connect(m_table, &QWidget::customContextMenuRequested, this,
            &MainWindow::onContextMenu);
    connect(m_table->selectionModel(), &QItemSelectionModel::selectionChanged, this,
            [this] { updateActionStates(); });
}

void MainWindow::onCategoryChanged() {
    QTreeWidgetItem* item = m_sidebar->currentItem();
    if (!item) return;
    const QVariant category = item->data(0, kCategoryRole);
    if (!category.isValid()) return;      // the "Categories" group header
    m_filter->setCategory(Category(category.toInt()));
    updateActionStates();
}

QVector<int> MainWindow::selectedTaskIds() const {
    QVector<int> ids;
    for (const QModelIndex& index : m_table->selectionModel()->selectedRows())
        ids.push_back(index.data(TaskModel::TaskIdRole).toInt());
    return ids;
}

void MainWindow::updateActionStates() {
    const QVector<int> ids = selectedTaskIds();
    const bool one = ids.size() == 1;

    bool anyRunning = false, anyStopped = false, anyFinished = false, anyLive = false;
    for (int id : ids) {
        const TaskInfo* t = m_model->find(id);
        if (!t) continue;
        if (t->running()) { anyRunning = true; anyLive = true; }
        else if (t->finished()) anyFinished = true;
        else { anyStopped = true; anyLive = true; }
    }

    m_pauseAction->setEnabled(anyRunning);
    m_resumeAction->setEnabled(anyStopped);
    m_cancelAction->setEnabled(anyLive);
    m_removeAction->setEnabled(!ids.isEmpty());
    m_openAction->setEnabled(anyFinished);
    m_folderAction->setEnabled(one);
    m_copyUrlAction->setEnabled(!ids.isEmpty());
}

void MainWindow::updateStatusBar() {
    const int active = m_model->activeCount();
    const double rate = m_model->totalRate();
    m_rateLabel->setText(active > 0
        ? tr("%1 active — %2").arg(active).arg(humanRate(rate))
        : tr("Idle"));

    setWindowTitle(active > 0
        ? tr("siphon — %1 downloading at %2").arg(active).arg(humanRate(rate))
        : QStringLiteral("siphon"));
    updateActionStates();
}

void MainWindow::onDoubleClicked(const QModelIndex& index) {
    const int id = index.data(TaskModel::TaskIdRole).toInt();
    if (id <= 0) return;
    DownloadWindow* window = windowFor(id, true);
    window->show();
    window->raise();
    window->activateWindow();
}

DownloadWindow* MainWindow::windowFor(int taskId, bool create) {
    if (auto it = m_windows.find(taskId); it != m_windows.end()) return *it;
    if (!create) return nullptr;

    auto* window = new DownloadWindow(taskId, m_link, nullptr);
    connect(window, &DownloadWindow::closed, this, [this](int id) {
        // Closed, not destroyed: reopening the same task should not lose the
        // rate history the graph has built up.
        if (auto* w = m_windows.value(id)) w->hide();
    });
    m_windows.insert(taskId, window);
    if (const TaskInfo* t = m_model->find(taskId)) window->update(*t);
    return window;
}

void MainWindow::refreshDownloadWindows() {
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        if (!it.value()->isVisible()) continue;
        if (const TaskInfo* t = m_model->find(it.key())) it.value()->update(*t);
    }
}

void MainWindow::onContextMenu(const QPoint& pos) {
    if (selectedTaskIds().isEmpty()) return;
    QMenu menu(this);
    menu.addAction(m_openAction);
    menu.addAction(m_folderAction);
    menu.addSeparator();
    menu.addAction(m_resumeAction);
    menu.addAction(m_pauseAction);
    menu.addAction(m_cancelAction);
    menu.addSeparator();
    menu.addAction(m_copyUrlAction);
    menu.addAction(m_removeAction);
    menu.exec(m_table->viewport()->mapToGlobal(pos));
}

void MainWindow::onTaskStateChanged(int id, const QString& state, const QString& error) {
    m_model->applyState(id, state, error);

    // A task the model has not seen was added by another client -- the browser
    // extension, almost always. Ask for the list rather than inventing a row.
    if (m_model->rowOf(id) < 0) {
        m_link->refresh();
        if (settings::openDownloadWindow() && state == QLatin1String("downloading")) {
            DownloadWindow* window = windowFor(id, true);
            window->show();
        }
        return;
    }

    if (settings::openDownloadWindow() && state == QLatin1String("downloading") &&
        !m_windows.contains(id)) {
        windowFor(id, true)->show();
    }
    refreshDownloadWindows();
}

void MainWindow::onTaskCompleted(const TaskInfo& task) {
    if (!settings::notifyOnComplete()) return;
    const QString title = tr("Download complete");
    const QString body = task.displayName();
    if (m_notifier->available()) m_notifier->notify(title, body);
    else m_tray->message(title, body);
}

void MainWindow::onTaskFailed(const TaskInfo& task) {
    const QString name = task.displayName();
    const QString body = task.needsCredentials
        ? tr("%1 — the sign-in it was started with is gone. Open the page in "
             "Chrome again and it will be handed back.").arg(name)
        : tr("%1 — %2").arg(name, task.error);
    if (m_notifier->available()) m_notifier->notify(tr("Download failed"), body);
    else m_tray->message(tr("Download failed"), body);
}

void MainWindow::addUrl() {
    AddDialog dialog(m_link->mediaAvailable(), this);
    if (dialog.exec() != QDialog::Accepted) return;
    m_link->add(dialog.url(), dialog.saveDir(), dialog.connections(),
                dialog.filename(), dialog.media(), dialog.format());
}

void MainWindow::openSettings() {
    SettingsDialog dialog(m_link, this);
    dialog.exec();
}

void MainWindow::pauseAll() {
    for (const TaskInfo& t : m_model->tasks())
        if (t.running()) m_link->pause(t.id);
}

void MainWindow::resumeAll() {
    for (const TaskInfo& t : m_model->tasks())
        if (!t.running() && !t.finished() && t.state != QLatin1String("cancelled"))
            m_link->resume(t.id);
}

void MainWindow::showAndRaise() {
    showNormal();
    raise();
    activateWindow();
}

void MainWindow::closeEvent(QCloseEvent* event) {
    settings::setMainWindowGeometry(saveGeometry());
    settings::setTableState(m_table->horizontalHeader()->saveState());

    // Closing the window is not quitting. The downloads are in siphond either
    // way, but the tray icon is this process, so hiding rather than exiting is
    // what keeps the progress ring on screen.
    if (!m_reallyQuitting && settings::closeToTray() && m_tray->available()) {
        hide();
        event->ignore();
        return;
    }
    for (DownloadWindow* window : m_windows) window->close();
    event->accept();
    QApplication::quit();
}

}  // namespace siphon::gui

#include "moc_main_window.cpp"
