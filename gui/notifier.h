#pragma once
// Desktop notifications.
//
// Straight to org.freedesktop.Notifications over DBus rather than through
// QSystemTrayIcon::showMessage. The tray route needs a StatusNotifierItem host,
// and on a Wayland session running a custom bar there may not be one -- in which
// case showMessage returns cheerfully and nothing appears. The notification
// daemon is a separate service and is almost always there even when the tray is
// not, so the two failure modes stay independent.

#include <QHash>
#include <QObject>
#include <QString>

namespace siphon::gui {

class Notifier : public QObject {
    Q_OBJECT

public:
    explicit Notifier(QObject* parent = nullptr);

    bool available() const { return m_available; }

    // `actionLabel`/`actionId` add a button; activated() carries the id back.
    void notify(const QString& title, const QString& body,
                const QString& actionId = QString(),
                const QString& actionLabel = QString());

signals:
    // The user clicked the notification's button. Carries the id given above.
    void actionInvoked(const QString& actionId);

private slots:
    // Connected with the SLOT() macro because the DBus signal is matched by
    // signature at runtime, not by a compile-time pointer.
    void onActionInvoked(uint id, const QString& key);

private:
    bool m_available = false;
    // Notification id -> the action id we registered, so a click on one
    // notification cannot trigger another's action.
    QHash<uint, QString> m_actions;
};

}  // namespace siphon::gui
