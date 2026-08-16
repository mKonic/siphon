#include "gui/settings.h"

#include <QByteArray>
#include <QDir>
#include <QSettings>
#include <QStandardPaths>

namespace siphon::gui::settings {
namespace {

QSettings& store() {
    // Under the same ~/.config/siphon the extension key lives in, so everything
    // this project owns in a user's home is in one place.
    static QSettings s(QDir::homePath() + QStringLiteral("/.config/siphon/gui.conf"),
                       QSettings::IniFormat);
    return s;
}

}  // namespace

QString saveDir() {
    const QString fallback =
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    return store().value(QStringLiteral("saveDir"), fallback).toString();
}
void setSaveDir(const QString& dir) { store().setValue(QStringLiteral("saveDir"), dir); }

int connections() { return store().value(QStringLiteral("connections"), 0).toInt(); }
void setConnections(int n) { store().setValue(QStringLiteral("connections"), n); }

bool notifyOnComplete() {
    return store().value(QStringLiteral("notifyOnComplete"), true).toBool();
}
void setNotifyOnComplete(bool on) {
    store().setValue(QStringLiteral("notifyOnComplete"), on);
}

bool closeToTray() { return store().value(QStringLiteral("closeToTray"), true).toBool(); }
void setCloseToTray(bool on) { store().setValue(QStringLiteral("closeToTray"), on); }

bool startMinimised() {
    return store().value(QStringLiteral("startMinimised"), false).toBool();
}
void setStartMinimised(bool on) {
    store().setValue(QStringLiteral("startMinimised"), on);
}

bool openDownloadWindow() {
    return store().value(QStringLiteral("openDownloadWindow"), false).toBool();
}
void setOpenDownloadWindow(bool on) {
    store().setValue(QStringLiteral("openDownloadWindow"), on);
}

bool closeWindowWhenDone() {
    return store().value(QStringLiteral("closeWindowWhenDone"), false).toBool();
}
void setCloseWindowWhenDone(bool on) {
    store().setValue(QStringLiteral("closeWindowWhenDone"), on);
}

QByteArray mainWindowGeometry() {
    return store().value(QStringLiteral("mainWindowGeometry")).toByteArray();
}
void setMainWindowGeometry(const QByteArray& geometry) {
    store().setValue(QStringLiteral("mainWindowGeometry"), geometry);
}

QByteArray tableState() {
    return store().value(QStringLiteral("tableState")).toByteArray();
}
void setTableState(const QByteArray& state) {
    store().setValue(QStringLiteral("tableState"), state);
}

}  // namespace siphon::gui::settings
