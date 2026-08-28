// siphon-gui -- the desktop application.
//
// A client of siphond and nothing more. It owns no downloads, holds no state
// worth losing, and can be killed at any moment without touching a transfer.
// Everything it knows it learned from the socket.

#include "core/platform/platform.h"
#include "gui/app_icon.h"
#include "gui/daemon_link.h"
#include "gui/main_window.h"
#include "gui/notifier.h"
#include "gui/settings.h"
#include "gui/task_model.h"
#include "gui/tray_icon.h"
#include "proto/siphon_version.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>

#include <cstring>

using namespace siphon::gui;

namespace {

// One window, not one per launch.
//
// Every "Download with siphon" click and every `siphon-gui` from a menu would
// otherwise start a second copy with its own tray icon and its own subscription.
// The second copy tells the first to show itself and exits.
//
// Per *user*, not per machine. QLocalServer puts this in a shared directory
// (/tmp on Linux), so a fixed name is one name for everybody logged in: the
// second user's window would hand off to the first user's copy and exit, and
// the removeServer below would try to unlink a socket it does not own. Neither
// failure says anything about users.
//
// It also makes the name unpredictable enough to matter slightly -- a fixed
// name in a world-writable directory can be squatted by anyone on the box,
// which is a cheap way to stop siphon-gui ever opening.
QString singleInstanceKey() {
    return QStringLiteral("siphon-gui-%1")
        .arg(QString::fromStdString(siphon::plat::user_tag()));
}

bool handOffToRunningInstance() {
    QLocalSocket socket;
    socket.connectToServer(singleInstanceKey());
    if (!socket.waitForConnected(300)) return false;
    socket.write("show");
    socket.waitForBytesWritten(300);
    return true;
}

QLocalServer* claimSingleInstance(MainWindow* window) {
    // A server left behind by a crash would refuse the name forever, and the
    // symptom -- "the window will not open" -- points nowhere near the cause.
    // Nothing answered on it a moment ago, so removing it is safe here.
    QLocalServer::removeServer(singleInstanceKey());

    auto* server = new QLocalServer(window);
    if (!server->listen(singleInstanceKey())) return server;

    QObject::connect(server, &QLocalServer::newConnection, window, [server, window] {
        QLocalSocket* client = server->nextPendingConnection();
        QObject::connect(client, &QLocalSocket::disconnected,
                         client, &QLocalSocket::deleteLater);
        window->showAndRaise();
    });
    return server;
}

}  // namespace

int main(int argc, char** argv) {
    // Writing the icon out for the installer, before anything needs a display.
    // The icon is drawn in code rather than shipped as a file, so the .desktop
    // entry needs something to put one on disk -- and an entry naming an icon
    // that is not there gets a blank square in the launcher and no error
    // anywhere. Handled ahead of QApplication so it works over ssh and in a
    // package build, where there is no session to connect to.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--write-icon") != 0 || i + 1 >= argc) continue;
        qputenv("QT_QPA_PLATFORM", "offscreen");
        QApplication headless(argc, argv);
        return appIconImage(128).save(QString::fromLocal8Bit(argv[i + 1]), "PNG")
                   ? 0 : 1;
    }

    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("siphon"));
    QApplication::setOrganizationName(QStringLiteral("siphon"));
    QApplication::setApplicationVersion(QString::fromLatin1(siphon::kVersionName));
    QApplication::setWindowIcon(appIcon());
    // Without this the tray icon is the only thing left after the window is
    // closed, and Qt would exit the moment the last window went away.
    QApplication::setQuitOnLastWindowClosed(false);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("siphon — a download manager with a Chrome bridge."));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption trayOption(QStringList{QStringLiteral("t"),
                                              QStringLiteral("tray")},
                                  QStringLiteral("Start in the tray."));
    parser.addOption(trayOption);
    parser.addPositionalArgument(QStringLiteral("url"),
                                 QStringLiteral("A URL to queue immediately."));
    parser.process(app);

    if (handOffToRunningInstance()) return 0;

    auto* link = new DaemonLink(&app);
    auto* model = new TaskModel(&app);
    auto* notifier = new Notifier(&app);
    auto* tray = new TrayIcon(model, &app);

    auto* window = new MainWindow(link, model, notifier, tray);
    claimSingleInstance(window);

    QObject::connect(link, &DaemonLink::tasksReloaded, model, &TaskModel::reload);
    QObject::connect(link, &DaemonLink::taskProgress, model, &TaskModel::applyProgress);

    QObject::connect(tray, &TrayIcon::showRequested, window, [window] {
        // A second click on the tray icon should put it away again, which is
        // what every other tray application does.
        if (window->isVisible() && !window->isMinimized()) window->hide();
        else window->showAndRaise();
    });
    QObject::connect(tray, &TrayIcon::addRequested, window, [window] {
        window->showAndRaise();
        window->addUrl();
    });
    QObject::connect(tray, &TrayIcon::pauseAllRequested, window, &MainWindow::pauseAll);
    QObject::connect(tray, &TrayIcon::resumeAllRequested, window, &MainWindow::resumeAll);
    QObject::connect(tray, &TrayIcon::settingsRequested, window, [window] {
        window->showAndRaise();
        window->openSettings();
    });
    QObject::connect(tray, &TrayIcon::quitRequested, &app, &QApplication::quit);

    if (tray->available()) tray->show();

    const bool startHidden = parser.isSet(trayOption) || settings::startMinimised();
    if (!startHidden || !tray->available()) window->show();

    // Connect after the window exists so the first status message has somewhere
    // to land, and after the event loop is running so a blocking connect cannot
    // delay the window appearing.
    QTimer::singleShot(0, link, &DaemonLink::open);

    for (const QString& url : parser.positionalArguments()) {
        QTimer::singleShot(200, link, [link, url] {
            link->add(url, siphon::gui::settings::saveDir(),
                      siphon::gui::settings::connections());
        });
    }

    return app.exec();
}
