#include "gui/settings.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>
#include <QTextStream>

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

namespace {

// ~/.config/autostart/siphon.desktop -- the freedesktop autostart spec, which
// every desktop environment that matters implements. Not a systemd user unit:
// a unit would start the window before the graphical session is ready, and a
// tray icon with no tray to sit in disappears silently.
QString autostartEntry() {
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (base.isEmpty()) base = QDir::homePath() + QStringLiteral("/.config");
    return base + QStringLiteral("/autostart/siphon.desktop");
}

}  // namespace

bool startOnLogin() { return QFile::exists(autostartEntry()); }

bool setStartOnLogin(bool on) {
    const QString path = autostartEntry();
    if (!on) return !QFile::exists(path) || QFile::remove(path);

    if (!QDir().mkpath(QFileInfo(path).path())) return false;

    // The running executable's own path, not the bare name. A session's PATH is
    // not the shell's and ~/.local/bin is not always on it, so a bare Exec is
    // an entry that silently does nothing at login -- which is indistinguishable
    // from the setting not having been saved.
    const QString exe = QCoreApplication::applicationFilePath();

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    QTextStream out(&file);
    out << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=siphon\n"
        << "Comment=Download manager\n"
        // --tray, always: something started without being asked for should not
        // put a window in front of whatever the user actually opened their
        // session to do. "Start in the tray" stays a separate setting because it
        // governs a launch the user asked for.
        << "Exec=" << exe << " --tray\n"
        << "Icon=siphon\n"
        << "Terminal=false\n"
        << "X-GNOME-Autostart-enabled=true\n";
    out.flush();
    // Report the write as failed if it failed. Returning true here and letting
    // the checkbox stay ticked is how a setting appears to save and then does
    // nothing at the next login.
    if (file.error() != QFile::NoError) { file.close(); return false; }
    file.close();
    return true;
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
