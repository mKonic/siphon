#pragma once
// Preferences, in tabs.
//
// Three of them, because they answer three different questions: what this window
// does, what the daemon does for every client including the browser, and where
// finished downloads end up. One scrolling column of group boxes was already at
// the edge of readable before the folder rules; the answer to a crowded dialog
// is fewer things on screen at once, not smaller ones.

#include <QDialog>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLineEdit;
class QSpinBox;
class QTableWidget;
class QWidget;

namespace siphon::gui {

class DaemonLink;

class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    SettingsDialog(DaemonLink* link, QWidget* parent = nullptr);

private:
    QWidget* buildWindowTab();
    QWidget* buildDownloadsTab();
    QWidget* buildFoldersTab();

    void load();
    void loadCategoryRules();
    // False when the daemon refused something, having said why. The dialog stays
    // open in that case: closing it would throw away what the user typed along
    // with the explanation of what was wrong with it.
    bool save();
    void browse();

    void addExtensionRow(const QString& ext, const QString& category);
    void removeExtensionRow();

    DaemonLink* m_link;

    QLineEdit* m_saveDir = nullptr;
    QSpinBox* m_connections = nullptr;
    QCheckBox* m_notify = nullptr;
    QCheckBox* m_closeToTray = nullptr;
    QCheckBox* m_startMinimised = nullptr;
    QCheckBox* m_startOnLogin = nullptr;
    QCheckBox* m_openWindow = nullptr;

    QSpinBox* m_maxActive = nullptr;
    QDoubleSpinBox* m_rate = nullptr;
    QComboBox* m_rateUnit = nullptr;
    QCheckBox* m_limitEnabled = nullptr;
    QCheckBox* m_sortByType = nullptr;

    QTableWidget* m_folders = nullptr;
    QTableWidget* m_extensions = nullptr;
    // What the daemon had when the dialog opened. Needed to tell a removed
    // override from one that was never there: the wire clears an override by
    // naming it with a null, so a row the user deleted has to be named too.
    QStringList m_loadedExtensions;
};

}  // namespace siphon::gui
