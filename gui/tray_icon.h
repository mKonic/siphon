#pragma once
// The tray presence: what makes siphon a thing that is running rather than a
// window that is open.
//
// The icon carries the aggregate progress as a ring, so the common case -- a
// download running while the window is closed -- is answerable at a glance
// without opening anything.

#include <QAction>
#include <QSystemTrayIcon>

class QMenu;

namespace siphon::gui {

class TaskModel;

class TrayIcon : public QObject {
    Q_OBJECT

public:
    TrayIcon(TaskModel* model, QObject* parent = nullptr);

    bool available() const;
    void show();
    void message(const QString& title, const QString& body);

public slots:
    void refresh();

signals:
    void showRequested();
    void addRequested();
    void pauseAllRequested();
    void resumeAllRequested();
    void settingsRequested();
    void quitRequested();

private:
    TaskModel* m_model;
    QSystemTrayIcon* m_icon = nullptr;
    QMenu* m_menu = nullptr;
    QAction* m_summary = nullptr;
    // The last progress the icon was drawn with, rounded. Redrawing seven
    // pixmaps several times a second for a change nobody can see is the kind of
    // thing that puts a background application in a CPU profile.
    int m_drawnPercent = -1;
};

}  // namespace siphon::gui
