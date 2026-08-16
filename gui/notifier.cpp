#include "gui/notifier.h"

#include "gui/app_icon.h"

#include <QBuffer>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDir>
#include <QStandardPaths>
#include <QVariantMap>

namespace siphon::gui {
namespace {

constexpr const char* kService = "org.freedesktop.Notifications";
constexpr const char* kPath    = "/org/freedesktop/Notifications";
constexpr const char* kIface   = "org.freedesktop.Notifications";

// The spec takes an icon by name or by path, not by pixmap over the wire (the
// image-data hint is a struct this would have to marshal by hand). Writing the
// drawn icon once into the runtime dir is far less code and lets any daemon load
// it the ordinary way.
QString iconPath() {
    static QString cached;
    if (!cached.isEmpty()) return cached;

    const QString dir =
        QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) +
        QStringLiteral("/siphon");
    QDir().mkpath(dir);
    const QString path = dir + QStringLiteral("/icon.png");
    if (appIcon().pixmap(128, 128).save(path, "PNG")) cached = path;
    return cached;
}

}  // namespace

Notifier::Notifier(QObject* parent) : QObject(parent) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;

    m_available = bus.interface() && bus.interface()->isServiceRegistered(kService);
    if (!m_available) return;

    bus.connect(QString(), QLatin1String(kPath), QLatin1String(kIface),
                QStringLiteral("ActionInvoked"), this,
                SLOT(onActionInvoked(uint, QString)));
}

void Notifier::notify(const QString& title, const QString& body,
                      const QString& actionId, const QString& actionLabel) {
    if (!m_available) return;

    QDBusInterface iface(QLatin1String(kService), QLatin1String(kPath),
                         QLatin1String(kIface), QDBusConnection::sessionBus());
    if (!iface.isValid()) return;

    QStringList actions;
    if (!actionId.isEmpty() && !actionLabel.isEmpty())
        actions << actionId << actionLabel;

    QVariantMap hints;
    // Replaces an earlier notification from this app rather than stacking, and
    // groups us under one name in the notification centre.
    hints[QStringLiteral("desktop-entry")] = QStringLiteral("siphon");
    hints[QStringLiteral("urgency")] = uchar(1);

    const QDBusReply<uint> reply = iface.call(
        QStringLiteral("Notify"), QStringLiteral("siphon"), uint(0), iconPath(),
        title, body, actions, hints, int(8000));

    if (reply.isValid() && !actionId.isEmpty())
        m_actions.insert(reply.value(), actionId);
}

void Notifier::onActionInvoked(uint id, const QString& key) {
    const QString actionId = m_actions.value(id);
    if (actionId.isEmpty() || key != actionId) return;
    m_actions.remove(id);
    emit actionInvoked(actionId);
}

}  // namespace siphon::gui

#include "moc_notifier.cpp"
