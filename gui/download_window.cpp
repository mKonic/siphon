#include "gui/download_window.h"

#include "gui/app_icon.h"
#include "gui/daemon_link.h"
#include "gui/settings.h"
#include "gui/speed_graph.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

namespace siphon::gui {

DownloadWindow::DownloadWindow(int taskId, DaemonLink* link, QWidget* parent)
    : QWidget(parent, Qt::Window), m_taskId(taskId), m_link(link) {
    setWindowIcon(appIcon());
    setAttribute(Qt::WA_DeleteOnClose, false);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(14, 14, 14, 12);
    outer->setSpacing(10);

    m_fileName = new QLabel(this);
    QFont nameFont = m_fileName->font();
    nameFont.setBold(true);
    nameFont.setPointSizeF(nameFont.pointSizeF() * 1.1);
    m_fileName->setFont(nameFont);
    m_fileName->setTextInteractionFlags(Qt::TextSelectableByMouse);
    outer->addWidget(m_fileName);

    m_url = new QLabel(this);
    m_url->setTextInteractionFlags(Qt::TextSelectableByMouse);
    // Elided rather than wrapped: a signed CDN URL is several hundred characters
    // and would otherwise decide the width of the whole window.
    m_url->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    QPalette dim = m_url->palette();
    dim.setColor(QPalette::WindowText, dim.color(QPalette::PlaceholderText));
    m_url->setPalette(dim);
    outer->addWidget(m_url);

    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 1000);
    m_bar->setTextVisible(true);
    outer->addWidget(m_bar);

    auto* stats = new QGroupBox(tr("Transfer"), this);
    auto* form = new QFormLayout(stats);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    m_status      = new QLabel(stats);
    m_transferred = new QLabel(stats);
    m_rate        = new QLabel(stats);
    m_left        = new QLabel(stats);
    m_conns       = new QLabel(stats);
    m_resumable   = new QLabel(stats);

    form->addRow(tr("Status:"), m_status);
    form->addRow(tr("Downloaded:"), m_transferred);
    form->addRow(tr("Transfer rate:"), m_rate);
    form->addRow(tr("Time left:"), m_left);
    form->addRow(tr("Connections:"), m_conns);
    form->addRow(tr("Resume capability:"), m_resumable);
    outer->addWidget(stats);

    m_graph = new SpeedGraph(this);
    outer->addWidget(m_graph, 1);

    m_error = new QLabel(this);
    m_error->setWordWrap(true);
    m_error->setVisible(false);
    QPalette warn = m_error->palette();
    warn.setColor(QPalette::WindowText, QColor(0xb9, 0x1c, 0x1c));
    m_error->setPalette(warn);
    outer->addWidget(m_error);

    m_closeWhenDone = new QCheckBox(tr("Close this window when the download finishes"),
                                    this);
    m_closeWhenDone->setChecked(settings::closeWindowWhenDone());
    connect(m_closeWhenDone, &QCheckBox::toggled, this, [](bool on) {
        settings::setCloseWindowWhenDone(on);
    });
    outer->addWidget(m_closeWhenDone);

    auto* buttons = new QHBoxLayout;
    m_open   = new QPushButton(tr("Open"), this);
    m_folder = new QPushButton(tr("Open folder"), this);
    m_pause  = new QPushButton(tr("Pause"), this);
    m_cancel = new QPushButton(tr("Cancel"), this);
    auto* close = new QPushButton(tr("Close"), this);

    buttons->addWidget(m_open);
    buttons->addWidget(m_folder);
    buttons->addStretch(1);
    buttons->addWidget(m_pause);
    buttons->addWidget(m_cancel);
    buttons->addWidget(close);
    outer->addLayout(buttons);

    connect(m_open, &QPushButton::clicked, this, &DownloadWindow::openFile);
    connect(m_folder, &QPushButton::clicked, this, &DownloadWindow::openFolder);
    connect(close, &QPushButton::clicked, this, &QWidget::close);
    connect(m_pause, &QPushButton::clicked, this, [this] {
        if (m_task.running()) m_link->pause(m_taskId);
        else m_link->resume(m_taskId);
    });
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        m_link->cancel(m_taskId);
    });

    resize(460, 470);
}

void DownloadWindow::update(const TaskInfo& task) {
    m_task = task;

    const QString name = task.displayName().isEmpty() ? tr("(resolving name…)")
                                                       : task.displayName();
    m_fileName->setText(name);
    setWindowTitle(task.total > 0 && task.running()
                       ? QStringLiteral("%1% — %2").arg(task.fraction() * 100.0, 0, 'f', 1)
                             .arg(name)
                       : name);

    m_url->setText(m_url->fontMetrics().elidedText(task.url, Qt::ElideMiddle,
                                                   qMax(200, width() - 40)));
    m_url->setToolTip(task.url);

    if (task.total > 0) {
        m_bar->setRange(0, 1000);
        m_bar->setValue(int(task.fraction() * 1000));
        m_bar->setFormat(QStringLiteral("%1%").arg(task.fraction() * 100.0, 0, 'f', 1));
    } else {
        // Range 0..0 is Qt's busy indicator. A bar sitting at 0% would claim the
        // size is known and nothing has arrived, and neither is true.
        m_bar->setRange(0, 0);
        m_bar->setFormat(QString());
    }

    m_status->setText(task.needsCredentials && !task.finished()
                          ? tr("Paused — needs sign-in again")
                          : stateLabel(task.state));
    m_transferred->setText(task.total > 0
        ? tr("%1 of %2").arg(humanBytes(task.downloaded), humanBytes(task.total))
        : humanBytes(task.downloaded));
    m_rate->setText(task.running() ? humanRate(task.rate) : QStringLiteral("—"));
    m_left->setText(task.running() ? humanEta(task.eta()) : QStringLiteral("—"));
    m_conns->setText(task.connections > 0
        ? tr("%1 (%2 segments)").arg(task.connections).arg(task.segments)
        : QStringLiteral("—"));
    // A download siphond split at all is one the server answered a ranged
    // request for, which is exactly what makes it resumable.
    m_resumable->setText(task.segments > 0 || task.total > 0 ? tr("Yes") : tr("Unknown"));

    m_error->setVisible(!task.error.isEmpty());
    m_error->setText(task.error);

    if (task.running()) m_graph->addSample(task.rate);

    m_pause->setText(task.running() ? tr("Pause") : tr("Resume"));
    m_pause->setEnabled(!task.finished() && task.state != QLatin1String("cancelled"));
    m_cancel->setEnabled(!task.finished() && task.state != QLatin1String("cancelled"));
    m_open->setEnabled(task.finished());
    m_folder->setEnabled(!task.path.isEmpty());

    if (m_wasRunning && task.finished() && m_closeWhenDone->isChecked()) close();
    m_wasRunning = task.running();
}

void DownloadWindow::openFile() {
    if (m_task.path.isEmpty()) return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(m_task.path));
}

void DownloadWindow::openFolder() {
    if (m_task.path.isEmpty()) return;
    // The containing directory, not the file: there is no portable "reveal"
    // and opening the file itself would launch it instead of showing it.
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(QFileInfo(m_task.path).absolutePath()));
}

void DownloadWindow::closeEvent(QCloseEvent* event) {
    emit closed(m_taskId);
    event->accept();
}

}  // namespace siphon::gui

#include "moc_download_window.cpp"
