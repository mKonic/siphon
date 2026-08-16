#pragma once
// "Add URL". The manual path, for a link that did not come through the browser.

#include <QDialog>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QSpinBox;

namespace siphon::gui {

class AddDialog : public QDialog {
    Q_OBJECT

public:
    // `mediaAvailable` is what the daemon said about yt-dlp on this machine. The
    // media controls are not merely disabled when it is false, they are absent:
    // an option that can only produce an error is worse than no option, and the
    // daemon refuses a media task outright when it cannot run one.
    explicit AddDialog(bool mediaAvailable, QWidget* parent = nullptr);

    QString url() const;
    QString saveDir() const;
    QString filename() const;
    int connections() const;
    // True when this should go to yt-dlp rather than the HTTP engine. Nothing
    // infers it from the URL: a video page and a direct link look identical, and
    // guessing wrong either saves an HTML page as a video or hands a 4 GB ISO to
    // a program looking for a video in it.
    bool media() const;
    QString format() const;

private:
    void browse();
    void prefillFromClipboard();

    QLineEdit* m_url = nullptr;
    QLineEdit* m_dir = nullptr;
    QLineEdit* m_name = nullptr;
    QSpinBox* m_connections = nullptr;
    QCheckBox* m_media = nullptr;      // null when the daemon has no yt-dlp
    QLineEdit* m_format = nullptr;     // null likewise
    QLabel* m_formatLabel = nullptr;
};

}  // namespace siphon::gui
