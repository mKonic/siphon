#pragma once
// The GUI's own preferences.
//
// Deliberately separate from the daemon's settings. `max_active` and the global
// speed limit live in siphond because they apply to every client -- the browser
// extension's downloads obey them too -- and a copy here would be a second
// answer to a question that already has one. What is here is only what the
// window itself needs to know.

#include <QString>

namespace siphon::gui::settings {

QString saveDir();
void setSaveDir(const QString& dir);

// 0 means "let siphond measure it", which is the default and the right answer
// for almost everyone: the useful number is a property of the server and the
// link, not of a settings page.
int connections();
void setConnections(int n);

bool notifyOnComplete();
void setNotifyOnComplete(bool on);

bool closeToTray();
void setCloseToTray(bool on);

bool startMinimised();
void setStartMinimised(bool on);

// Start the desktop app at login.
//
// Note what this is *not* for: siphond does not need it. The daemon is started
// on demand by socket activation, so a download begun from the browser works
// with nothing running and no window open -- which is the whole point of the
// daemon and is why this is a window preference rather than an install option.
//
// What it buys is the tray presence: progress in the corner of the screen and a
// notification when something finishes, without having to open anything first.
// That is what IDM does and it is the one thing a daemon cannot do for itself.
//
// Unlike every other setting here this one is not stored in gui.conf -- the
// state *is* the presence or absence of a file in the XDG autostart directory,
// and a second copy of the answer in a config file is a copy that can disagree
// with what actually happens at login.
bool startOnLogin();
// Returns false if the entry could not be written or removed; the caller should
// leave the checkbox showing what is true rather than what was asked for.
bool setStartOnLogin(bool on);

// Show the per-download window automatically when a download starts, the way
// IDM does. Off by default -- with the browser extension feeding it, a window
// per download becomes a window storm.
bool openDownloadWindow();
void setOpenDownloadWindow(bool on);

bool closeWindowWhenDone();
void setCloseWindowWhenDone(bool on);

QByteArray mainWindowGeometry();
void setMainWindowGeometry(const QByteArray& geometry);
QByteArray tableState();
void setTableState(const QByteArray& state);

}  // namespace siphon::gui::settings
