#pragma once
// The per-download window: IDM's progress dialog.
//
// One per task, opened by double-clicking a row or automatically when a download
// starts if that is turned on. It is a window rather than a dialog so it can be
// left open beside other things, and closing it never touches the download --
// the download does not live here, it lives in siphond.

#include "gui/task_info.h"

#include <QWidget>

class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;

namespace siphon::gui {

class DaemonLink;
class SpeedGraph;

class DownloadWindow : public QWidget {
    Q_OBJECT

public:
    DownloadWindow(int taskId, DaemonLink* link, QWidget* parent = nullptr);

    int taskId() const { return m_taskId; }
    void update(const TaskInfo& task);

signals:
    void closed(int taskId);

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void openFile();
    void openFolder();

    int m_taskId;
    DaemonLink* m_link;
    TaskInfo m_task;
    bool m_wasRunning = false;

    QLabel* m_fileName = nullptr;
    QLabel* m_url = nullptr;
    QProgressBar* m_bar = nullptr;
    QLabel* m_status = nullptr;
    QLabel* m_transferred = nullptr;
    QLabel* m_rate = nullptr;
    QLabel* m_left = nullptr;
    QLabel* m_conns = nullptr;
    QLabel* m_resumable = nullptr;
    QLabel* m_error = nullptr;
    SpeedGraph* m_graph = nullptr;

    QPushButton* m_pause = nullptr;
    QPushButton* m_cancel = nullptr;
    QPushButton* m_open = nullptr;
    QPushButton* m_folder = nullptr;
    QCheckBox* m_closeWhenDone = nullptr;
};

}  // namespace siphon::gui
