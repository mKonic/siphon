#include "gui/add_dialog.h"

#include "gui/settings.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QUrl>
#include <QVBoxLayout>

namespace siphon::gui {

AddDialog::AddDialog(bool mediaAvailable, QWidget* parent) : QDialog(parent) {
    setWindowTitle(tr("Add download"));
    setMinimumWidth(520);

    auto* outer = new QVBoxLayout(this);
    auto* form = new QFormLayout;

    m_url = new QLineEdit(this);
    m_url->setPlaceholderText(QStringLiteral("https://…"));
    form->addRow(tr("Address:"), m_url);

    auto* dirRow = new QHBoxLayout;
    m_dir = new QLineEdit(settings::saveDir(), this);
    auto* browse = new QPushButton(tr("Browse…"), this);
    dirRow->addWidget(m_dir, 1);
    dirRow->addWidget(browse);
    form->addRow(tr("Save to:"), dirRow);

    m_name = new QLineEdit(this);
    m_name->setPlaceholderText(tr("leave empty to use the name the server gives"));
    form->addRow(tr("Save as:"), m_name);

    m_connections = new QSpinBox(this);
    m_connections->setRange(0, 64);
    m_connections->setValue(settings::connections());
    m_connections->setSpecialValueText(tr("Automatic"));
    m_connections->setToolTip(
        tr("0 lets siphond measure it: it adds connections while each one still "
           "pays for itself and stops when it does not. The right number is a "
           "property of the server, not a preference."));
    form->addRow(tr("Connections:"), m_connections);

    if (mediaAvailable) {
        m_media = new QCheckBox(tr("This address is a page with a video or audio "
                                   "on it"), this);
        m_media->setToolTip(
            tr("Hands the page to yt-dlp instead of downloading it. Tick this for "
               "a video page; leave it clear for a direct link to a file. The two "
               "look the same, so siphon does not guess."));
        form->addRow(QString(), m_media);

        m_format = new QLineEdit(this);
        m_format->setPlaceholderText(tr("leave empty for yt-dlp's own choice"));
        m_format->setToolTip(tr("Passed to yt-dlp as --format, e.g. bv*+ba/b"));
        m_formatLabel = new QLabel(tr("Quality:"), this);
        form->addRow(m_formatLabel, m_format);

        // The format field only means anything to yt-dlp, and the connection
        // count only means anything to the HTTP engine -- a subprocess has no
        // segment map to split. Showing both as live at once would invite
        // setting a number that is silently ignored.
        auto mediaToggled = [this](bool on) {
            m_formatLabel->setEnabled(on);
            m_format->setEnabled(on);
            m_connections->setEnabled(!on);
        };
        connect(m_media, &QCheckBox::toggled, this, mediaToggled);
        mediaToggled(false);
    }

    outer->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         this);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Download"));
    outer->addWidget(buttons);

    connect(browse, &QPushButton::clicked, this, &AddDialog::browse);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    // Only a plausible URL is worth queueing, and the daemon will refuse
    // anything that is not http(s) anyway -- better to grey the button than to
    // send a request whose only outcome is an error dialog.
    auto validate = [this, buttons] {
        const QString text = m_url->text().trimmed();
        buttons->button(QDialogButtonBox::Ok)
            ->setEnabled(text.startsWith(QLatin1String("http://")) ||
                         text.startsWith(QLatin1String("https://")));
    };
    connect(m_url, &QLineEdit::textChanged, this, validate);

    prefillFromClipboard();
    validate();
    m_url->setFocus();
}

void AddDialog::prefillFromClipboard() {
    // What IDM does, and the reason it feels quick: the URL is almost always the
    // thing that was just copied.
    const QString text = QApplication::clipboard()->text().trimmed();
    if (text.startsWith(QLatin1String("http://")) ||
        text.startsWith(QLatin1String("https://"))) {
        m_url->setText(text);
        m_url->selectAll();
    }
}

void AddDialog::browse() {
    const QString dir = QFileDialog::getExistingDirectory(
        this, tr("Save downloads to"), m_dir->text());
    if (!dir.isEmpty()) m_dir->setText(dir);
}

QString AddDialog::url() const { return m_url->text().trimmed(); }
QString AddDialog::saveDir() const { return m_dir->text().trimmed(); }
QString AddDialog::filename() const { return m_name->text().trimmed(); }
int AddDialog::connections() const { return m_connections->value(); }
bool AddDialog::media() const { return m_media && m_media->isChecked(); }
QString AddDialog::format() const {
    return media() && m_format ? m_format->text().trimmed() : QString();
}

}  // namespace siphon::gui

#include "moc_add_dialog.cpp"
