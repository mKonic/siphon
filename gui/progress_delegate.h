#pragma once
// Draws the progress column as a real bar.
//
// Through QStyle rather than by painting rectangles, so it picks up the desktop
// theme -- on a KDE session that means the bar looks like every other bar on the
// machine, which is the entire reason for choosing Qt Widgets here.

#include <QStyledItemDelegate>

namespace siphon::gui {

class ProgressDelegate : public QStyledItemDelegate {
    Q_OBJECT

public:
    explicit ProgressDelegate(QObject* parent = nullptr);
    ~ProgressDelegate() override;

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option,
                   const QModelIndex& index) const override;
};

}  // namespace siphon::gui
