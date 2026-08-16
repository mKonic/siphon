#pragma once
// The manager window: everything, in one list, with the sidebar that narrows it.
//
// This is a *client* of siphond and nothing more. Closing it does not stop a
// download, quitting it does not stop a download, and it holds no state that
// would be lost if it crashed. That is the whole reason the daemon exists.

#include "gui/task_info.h"

#include <QHash>
#include <QMainWindow>

class QLabel;
class QTableView;
class QTreeWidget;
class QTreeWidgetItem;

namespace siphon::gui {

class CategoryFilter;
class DaemonLink;
class DownloadWindow;
class Notifier;
class TaskModel;
class TrayIcon;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow(DaemonLink* link, TaskModel* model, Notifier* notifier,
               TrayIcon* tray, QWidget* parent = nullptr);
    ~MainWindow() override;

public slots:
    void addUrl();
    void openSettings();
    void pauseAll();
    void resumeAll();
    void showAndRaise();

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void buildSidebar();
    void relabelCategories();
    void buildTable();
    void buildActions();
    void updateActionStates();
    void updateStatusBar();
    void onCategoryChanged();
    void onDoubleClicked(const QModelIndex& index);
    void onContextMenu(const QPoint& pos);
    void onTaskCompleted(const TaskInfo& task);
    void onTaskFailed(const TaskInfo& task);
    void onTaskStateChanged(int id, const QString& state, const QString& error);

    // Every selected task's id, in view order.
    QVector<int> selectedTaskIds() const;
    DownloadWindow* windowFor(int taskId, bool create);
    void refreshDownloadWindows();

    DaemonLink* m_link;
    TaskModel* m_model;
    Notifier* m_notifier;
    TrayIcon* m_tray;
    CategoryFilter* m_filter = nullptr;

    QTreeWidget* m_sidebar = nullptr;
    // Keyed by FileCategory, so the daemon's folder names can be pushed onto the
    // rows whenever they change.
    QHash<int, QTreeWidgetItem*> m_categoryItems;
    QTableView* m_table = nullptr;
    QLabel* m_connectionLabel = nullptr;
    QLabel* m_rateLabel = nullptr;

    QAction* m_addAction = nullptr;
    QAction* m_resumeAction = nullptr;
    QAction* m_pauseAction = nullptr;
    QAction* m_cancelAction = nullptr;
    QAction* m_removeAction = nullptr;
    QAction* m_openAction = nullptr;
    QAction* m_folderAction = nullptr;
    QAction* m_copyUrlAction = nullptr;
    QAction* m_settingsAction = nullptr;

    QHash<int, DownloadWindow*> m_windows;
    bool m_reallyQuitting = false;
};

}  // namespace siphon::gui
