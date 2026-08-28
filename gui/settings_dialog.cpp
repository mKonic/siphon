#include "gui/settings_dialog.h"

#include "core/categories.h"
#include "gui/daemon_link.h"
#include "gui/settings.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>

namespace siphon::gui {
namespace {

// Every category a user can name a folder for, in the order the sidebar lists
// them -- Other last, because it is the fallback rather than a kind.
constexpr FileCategory kFolderRows[] = {
    FileCategory::Compressed, FileCategory::Documents, FileCategory::Music,
    FileCategory::Programs,   FileCategory::Video,     FileCategory::Other,
};

// Title case for a row label, from the built-in folder name. Other has no
// folder, so it gets a word of its own.
QString kindLabel(FileCategory category) {
    const QString folder = QString::fromStdString(category_dir(category));
    return folder.isEmpty() ? QObject::tr("Everything else") : folder;
}

void fillCategoryCombo(QComboBox* combo) {
    for (FileCategory c : kAllCategories)
        combo->addItem(kindLabel(c), QString::fromStdString(category_name(c)));
}

QPalette dimmed(const QPalette& base) {
    QPalette dim = base;
    dim.setColor(QPalette::WindowText, dim.color(QPalette::PlaceholderText));
    return dim;
}

}  // namespace

SettingsDialog::SettingsDialog(DaemonLink* link, QWidget* parent)
    : QDialog(parent), m_link(link) {
    setWindowTitle(tr("siphon settings"));
    setMinimumWidth(560);
    // Tall enough that the Folders tab -- the one with two tables in it -- opens
    // with both of them usable. The other two tabs are shorter and simply get
    // whitespace, which is cheaper than a dialog that resizes when it is
    // switched.
    setMinimumHeight(640);

    auto* outer = new QVBoxLayout(this);
    auto* tabs = new QTabWidget(this);
    tabs->addTab(buildWindowTab(), tr("This window"));
    tabs->addTab(buildDownloadsTab(), tr("Downloads"));
    tabs->addTab(buildFoldersTab(), tr("Folders"));
    outer->addWidget(tabs);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         this);
    outer->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (save()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    load();
}

QWidget* SettingsDialog::buildWindowTab() {
    auto* page = new QWidget(this);
    auto* form = new QFormLayout(page);

    auto* dirRow = new QHBoxLayout;
    m_saveDir = new QLineEdit(page);
    auto* browseButton = new QPushButton(tr("Browse…"), page);
    dirRow->addWidget(m_saveDir, 1);
    dirRow->addWidget(browseButton);
    form->addRow(tr("Save downloads to:"), dirRow);

    m_connections = new QSpinBox(page);
    m_connections->setRange(0, 64);
    m_connections->setSpecialValueText(tr("Automatic"));
    m_connections->setToolTip(
        tr("0 lets siphond measure it, which is almost always the right answer: "
           "it adds a connection while each new one still pays for itself."));
    form->addRow(tr("Connections per download:"), m_connections);

    m_notify = new QCheckBox(tr("Show a notification when a download finishes"), page);
    m_openWindow = new QCheckBox(tr("Open a progress window for each download"), page);
    m_closeToTray = new QCheckBox(tr("Closing the window keeps siphon in the tray"), page);
    m_startMinimised = new QCheckBox(tr("Start in the tray"), page);
    m_startOnLogin = new QCheckBox(tr("Start siphon when I log in"), page);
    m_startOnLogin->setToolTip(
        tr("Downloads do not need this: siphond is started on demand, so a "
           "download begun from the browser works with nothing open. This is "
           "for the tray -- progress in the corner and a notification when "
           "something finishes, without opening anything first."));
    form->addRow(m_notify);
    form->addRow(m_openWindow);
    form->addRow(m_closeToTray);
    form->addRow(m_startMinimised);
    form->addRow(m_startOnLogin);

    connect(browseButton, &QPushButton::clicked, this, &SettingsDialog::browse);
    return page;
}

QWidget* SettingsDialog::buildDownloadsTab() {
    auto* page = new QWidget(this);
    auto* form = new QFormLayout(page);

    auto* note = new QLabel(
        tr("These live in the daemon, so downloads started from the browser obey "
           "them too."), page);
    note->setWordWrap(true);
    note->setPalette(dimmed(note->palette()));
    form->addRow(note);

    m_maxActive = new QSpinBox(page);
    m_maxActive->setRange(1, 32);
    form->addRow(tr("Downloads at once:"), m_maxActive);

    auto* rateRow = new QHBoxLayout;
    m_limitEnabled = new QCheckBox(tr("Limit to"), page);
    m_rate = new QDoubleSpinBox(page);
    m_rate->setRange(0.1, 100000.0);
    m_rate->setDecimals(1);
    m_rateUnit = new QComboBox(page);
    m_rateUnit->addItems({QStringLiteral("KiB/s"), QStringLiteral("MiB/s")});
    rateRow->addWidget(m_limitEnabled);
    rateRow->addWidget(m_rate, 1);
    rateRow->addWidget(m_rateUnit);
    form->addRow(tr("Speed:"), rateRow);

    // Short enough to fit on one line at any sensible width. A wrapped label in
    // a QFormLayout only gets the height it asked for at its *original* width,
    // so a paragraph here is a paragraph with its last line cut off.
    m_rate->setToolTip(
        tr("Shared out between connections rather than applied to each, so the "
           "machine obeys the number — a limit that let eight connections use "
           "eight times it would be the opposite of what setting one means."));
    auto* rateNote = new QLabel(tr("Shared between connections, not per connection."),
                                page);
    rateNote->setPalette(dimmed(rateNote->palette()));
    form->addRow(QString(), rateNote);

    connect(m_limitEnabled, &QCheckBox::toggled, m_rate, &QWidget::setEnabled);
    connect(m_limitEnabled, &QCheckBox::toggled, m_rateUnit, &QWidget::setEnabled);
    return page;
}

QWidget* SettingsDialog::buildFoldersTab() {
    auto* page = new QWidget(this);
    auto* column = new QVBoxLayout(page);

    m_sortByType = new QCheckBox(
        tr("File each download into a folder for its kind"), page);
    m_sortByType->setToolTip(
        tr("The kind is worked out from the name the server gives, so it is "
           "decided after the request rather than guessed from the link."));
    column->addWidget(m_sortByType);

    auto* folderNote = new QLabel(
        tr("Leave a name empty to keep that kind loose in the download "
           "directory. A name may contain a “/” to nest, as in Media/Video."),
        page);
    folderNote->setWordWrap(true);
    folderNote->setPalette(dimmed(folderNote->palette()));
    column->addWidget(folderNote);

    const int folderRows = int(std::size(kFolderRows));
    m_folders = new QTableWidget(folderRows, 2, page);
    m_folders->setHorizontalHeaderLabels({tr("Kind"), tr("Folder")});
    m_folders->verticalHeader()->setVisible(false);
    m_folders->verticalHeader()->setDefaultSectionSize(28);
    m_folders->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_folders->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_folders->setSelectionMode(QAbstractItemView::NoSelection);
    for (int row = 0; row < folderRows; ++row) {
        auto* kind = new QTableWidgetItem(kindLabel(kFolderRows[row]));
        kind->setFlags(Qt::ItemIsEnabled);
        m_folders->setItem(row, 0, kind);
        m_folders->setItem(row, 1, new QTableWidgetItem(QString()));
    }
    // Exactly as tall as its contents. The row count is fixed at six and can
    // never grow, so a scroll area here would only ever hide two of them behind
    // a bar -- which is how a renamed folder ends up looking like it was not
    // saved.
    m_folders->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_folders->setFixedHeight(m_folders->horizontalHeader()->sizeHint().height() +
                              folderRows * 28 + 2 * m_folders->frameWidth());
    column->addWidget(m_folders);

    auto* extNote = new QLabel(
        tr("Extensions that should not go where the built-in table puts them."),
        page);
    extNote->setWordWrap(true);
    extNote->setPalette(dimmed(extNote->palette()));
    column->addWidget(extNote);

    m_extensions = new QTableWidget(0, 2, page);
    m_extensions->setHorizontalHeaderLabels({tr("Extension"), tr("Filed as")});
    m_extensions->verticalHeader()->setVisible(false);
    m_extensions->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_extensions->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_extensions->setSelectionBehavior(QAbstractItemView::SelectRows);
    column->addWidget(m_extensions, 1);

    auto* buttonRow = new QHBoxLayout;
    auto* add = new QPushButton(tr("Add"), page);
    auto* remove = new QPushButton(tr("Remove"), page);
    buttonRow->addStretch(1);
    buttonRow->addWidget(add);
    buttonRow->addWidget(remove);
    column->addLayout(buttonRow);

    connect(add, &QPushButton::clicked, this, [this] {
        addExtensionRow(QString(), QString());
        m_extensions->editItem(m_extensions->item(m_extensions->rowCount() - 1, 0));
    });
    connect(remove, &QPushButton::clicked, this, &SettingsDialog::removeExtensionRow);
    return page;
}

void SettingsDialog::addExtensionRow(const QString& ext, const QString& category) {
    const int row = m_extensions->rowCount();
    m_extensions->insertRow(row);
    m_extensions->setItem(row, 0, new QTableWidgetItem(ext));

    auto* combo = new QComboBox(m_extensions);
    fillCategoryCombo(combo);
    const int index = combo->findData(category.isEmpty()
                                          ? QStringLiteral("other") : category);
    combo->setCurrentIndex(index >= 0 ? index : 0);
    m_extensions->setCellWidget(row, 1, combo);
}

void SettingsDialog::removeExtensionRow() {
    const auto rows = m_extensions->selectionModel()->selectedRows();
    // Back to front: removing row 2 renumbers everything after it, and a
    // forward loop deletes the wrong rows the moment two are selected.
    QList<int> indices;
    for (const QModelIndex& index : rows) indices.push_back(index.row());
    std::sort(indices.begin(), indices.end(), std::greater<int>());
    for (int row : indices) m_extensions->removeRow(row);
}

void SettingsDialog::load() {
    m_saveDir->setText(settings::saveDir());
    m_connections->setValue(settings::connections());
    m_notify->setChecked(settings::notifyOnComplete());
    m_openWindow->setChecked(settings::openDownloadWindow());
    m_closeToTray->setChecked(settings::closeToTray());
    m_startMinimised->setChecked(settings::startMinimised());
    m_startOnLogin->setChecked(settings::startOnLogin());

    // Asked of the daemon rather than remembered here: it is the daemon's
    // number, and a second copy would drift the moment the CLI changed it.
    QJsonObject query;
    query["type"] = QStringLiteral("limit");
    const QJsonObject reply = m_link->request(query);

    QJsonObject configQuery;
    configQuery["type"] = QStringLiteral("config");
    const QJsonObject config = m_link->request(configQuery);
    m_sortByType->setChecked(config.value("sort_by_type").toBool());
    loadCategoryRules();

    const int maxActive = reply.value("max_active").toInt(4);
    const qint64 rate = qint64(reply.value("bytes_per_sec").toDouble());

    m_maxActive->setValue(maxActive > 0 ? maxActive : 4);
    m_limitEnabled->setChecked(rate > 0);
    m_rate->setEnabled(rate > 0);
    m_rateUnit->setEnabled(rate > 0);
    if (rate >= 1024 * 1024) {
        m_rateUnit->setCurrentIndex(1);
        m_rate->setValue(double(rate) / (1024.0 * 1024.0));
    } else {
        m_rateUnit->setCurrentIndex(0);
        m_rate->setValue(rate > 0 ? double(rate) / 1024.0 : 500.0);
    }
}

void SettingsDialog::loadCategoryRules() {
    // The link's copy, which the `config` request above has just refreshed. The
    // effective names, not the overrides: the field shows what the folder is
    // called, and a blank one has to mean "loose in the download directory"
    // rather than "unchanged".
    const CategoryRules& rules = m_link->categoryRules();
    for (int row = 0; row < int(std::size(kFolderRows)); ++row) {
        const FileCategory category = kFolderRows[row];
        m_folders->item(row, 1)->setText(
            QString::fromStdString(rules.category_dir(category)));
    }

    m_extensions->setRowCount(0);
    m_loadedExtensions.clear();
    for (const auto& [ext, category] : rules.extensions()) {
        const QString key = QString::fromStdString(ext);
        m_loadedExtensions.push_back(key);
        addExtensionRow(key, QString::fromStdString(category_name(category)));
    }
}

bool SettingsDialog::save() {
    settings::setSaveDir(m_saveDir->text());
    settings::setConnections(m_connections->value());
    settings::setNotifyOnComplete(m_notify->isChecked());
    settings::setOpenDownloadWindow(m_openWindow->isChecked());
    settings::setCloseToTray(m_closeToTray->isChecked());
    settings::setStartMinimised(m_startMinimised->isChecked());
    if (!settings::setStartOnLogin(m_startOnLogin->isChecked())) {
        // Show what is true, not what was asked for. A checkbox that stays
        // ticked after a failed write is a setting that appears to have saved
        // and then does nothing at the next login.
        m_startOnLogin->setChecked(settings::startOnLogin());
        QMessageBox::warning(this, tr("siphon"),
                             tr("Could not change the login entry. Check that "
                                "the autostart directory is writable."));
    }

    qint64 bytes = 0;
    if (m_limitEnabled->isChecked()) {
        const double multiplier = m_rateUnit->currentIndex() == 1 ? 1024.0 * 1024.0
                                                                  : 1024.0;
        bytes = qint64(m_rate->value() * multiplier);
    }
    m_link->setLimits(bytes, m_maxActive->value());
    m_link->setSortByType(m_sortByType->isChecked());

    QJsonObject folders;
    for (int row = 0; row < int(std::size(kFolderRows)); ++row) {
        const FileCategory category = kFolderRows[row];
        const QString name = m_folders->item(row, 1)->text().trimmed();
        const QString builtin = QString::fromStdString(category_dir(category));
        const QLatin1String key(category_name(category));
        // A field left at the built-in name clears the override rather than
        // pinning it. Otherwise every user who opened this dialog once would be
        // frozen on the folder names of the build they opened it with.
        if (name == builtin) folders[key] = QJsonValue();
        else folders[key] = name;
    }

    QJsonObject extensions;
    QStringList kept;
    for (int row = 0; row < m_extensions->rowCount(); ++row) {
        const QString ext = m_extensions->item(row, 0)->text().trimmed();
        if (ext.isEmpty()) continue;   // an Add the user never filled in
        const auto* combo = qobject_cast<QComboBox*>(m_extensions->cellWidget(row, 1));
        if (!combo) continue;
        const QString normalised =
            QString::fromStdString(CategoryRules::normalise_extension(ext.toStdString()));
        kept.push_back(normalised.isEmpty() ? ext : normalised);
        extensions[ext] = combo->currentData().toString();
    }
    // A row the user deleted is not absent from the request -- absent means
    // "leave it alone" under merge semantics. It has to be named with a null.
    for (const QString& ext : m_loadedExtensions)
        if (!kept.contains(ext) && !extensions.contains(ext))
            extensions[ext] = QJsonValue();

    QJsonObject changes;
    changes["folders"] = folders;
    changes["extensions"] = extensions;

    QString error;
    if (!m_link->applyCategoryRules(changes, &error)) {
        QMessageBox::warning(this, tr("siphon settings"),
                             tr("siphond would not accept these folder rules:\n\n%1")
                                 .arg(error));
        return false;
    }
    return true;
}

void SettingsDialog::browse() {
    const QString dir = QFileDialog::getExistingDirectory(
        this, tr("Save downloads to"), m_saveDir->text());
    if (!dir.isEmpty()) m_saveDir->setText(dir);
}

}  // namespace siphon::gui

#include "moc_settings_dialog.cpp"
