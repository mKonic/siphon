#include "gui/tray_icon.h"

#include "gui/app_icon.h"
#include "gui/task_model.h"

#include <QAction>
#include <QMenu>

namespace siphon::gui {

TrayIcon::TrayIcon(TaskModel* model, QObject* parent)
    : QObject(parent), m_model(model) {
    m_menu = new QMenu;

    m_summary = m_menu->addAction(tr("No downloads"));
    m_summary->setEnabled(false);
    m_menu->addSeparator();

    auto* showAction = m_menu->addAction(tr("Show siphon"));
    auto* addAction = m_menu->addAction(tr("Add URL…"));
    m_menu->addSeparator();
    auto* pauseAll = m_menu->addAction(tr("Pause all"));
    auto* resumeAll = m_menu->addAction(tr("Resume all"));
    m_menu->addSeparator();
    auto* settingsAction = m_menu->addAction(tr("Settings…"));
    m_menu->addSeparator();
    auto* quitAction = m_menu->addAction(tr("Quit siphon"));

    connect(showAction, &QAction::triggered, this, &TrayIcon::showRequested);
    connect(addAction, &QAction::triggered, this, &TrayIcon::addRequested);
    connect(pauseAll, &QAction::triggered, this, &TrayIcon::pauseAllRequested);
    connect(resumeAll, &QAction::triggered, this, &TrayIcon::resumeAllRequested);
    connect(settingsAction, &QAction::triggered, this, &TrayIcon::settingsRequested);
    connect(quitAction, &QAction::triggered, this, &TrayIcon::quitRequested);

    m_icon = new QSystemTrayIcon(appIcon(), this);
    m_icon->setContextMenu(m_menu);
    m_icon->setToolTip(QStringLiteral("siphon"));

    connect(m_icon, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason reason) {
                // A left click shows the window; the right click is the menu and
                // Qt handles it. Trigger and DoubleClick both, because which one
                // a bar sends is not consistent between implementations.
                if (reason == QSystemTrayIcon::Trigger ||
                    reason == QSystemTrayIcon::DoubleClick)
                    emit showRequested();
            });

    connect(m_model, &TaskModel::aggregateChanged, this, &TrayIcon::refresh);
}

bool TrayIcon::available() const { return QSystemTrayIcon::isSystemTrayAvailable(); }

void TrayIcon::show() { m_icon->show(); }

void TrayIcon::message(const QString& title, const QString& body) {
    // Only reached when there is no notification daemon; see gui/notifier.h.
    if (m_icon->isVisible()) m_icon->showMessage(title, body, appIcon(), 6000);
}

void TrayIcon::refresh() {
    const int active = m_model->activeCount();
    const double rate = m_model->totalRate();

    if (active == 0) {
        m_summary->setText(tr("No active downloads"));
        m_icon->setToolTip(QStringLiteral("siphon"));
        if (m_drawnPercent != -1) {
            m_icon->setIcon(appIcon());
            m_drawnPercent = -1;
        }
        return;
    }

    // Weighted by bytes rather than averaging the percentages: a 4 GB file at 10%
    // and a 2 MB file at 90% are not "50% done" in any sense the user means.
    qint64 done = 0, total = 0;
    for (const TaskInfo& t : m_model->tasks()) {
        if (!t.running() || t.total <= 0) continue;
        done += t.downloaded;
        total += t.total;
    }
    const double fraction = total > 0 ? double(done) / double(total) : -1.0;

    const QString summary = tr("%n download(s) — %1", "", active).arg(humanRate(rate));
    m_summary->setText(summary);
    m_icon->setToolTip(total > 0
        ? QStringLiteral("siphon — %1%  (%2)").arg(fraction * 100.0, 0, 'f', 0)
              .arg(humanRate(rate))
        : QStringLiteral("siphon — %1").arg(humanRate(rate)));

    const int percent = fraction >= 0 ? int(fraction * 100.0) : -1;
    if (percent != m_drawnPercent) {
        m_icon->setIcon(appIcon(fraction));
        m_drawnPercent = percent;
    }
}

}  // namespace siphon::gui

#include "moc_tray_icon.cpp"
