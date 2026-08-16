#include "gui/progress_delegate.h"

#include "gui/task_model.h"

#include <QApplication>
#include <QPainter>
#include <QPainterPath>

namespace siphon::gui {

ProgressDelegate::ProgressDelegate(QObject* parent) : QStyledItemDelegate(parent) {}

ProgressDelegate::~ProgressDelegate() = default;

void ProgressDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                             const QModelIndex& index) const {
    if (index.column() != TaskModel::Progress) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }

    // The row's selection background still has to be drawn, or a selected row
    // shows an unpainted gap exactly where the bar is.
    QStyleOptionViewItem background = option;
    initStyleOption(&background, index);
    background.text.clear();
    QApplication::style()->drawControl(QStyle::CE_ItemViewItem, &background, painter,
                                       option.widget);

    // Drawn here rather than handed to QStyle::CE_ProgressBar.
    //
    // Breeze decides a progress bar's orientation for itself and gets it wrong
    // for an option built by hand: it draws a *vertical* bar into this wide,
    // short rect, so the fill grows bottom to top and appears as a thin band
    // along the bottom edge. Neither setting State_Horizontal on the option nor
    // passing a real horizontal QProgressBar as the style's widget overrides it.
    // Twenty lines of QPainter always draw the bar that was asked for, and
    // taking every colour from the palette keeps it themed anyway.
    const double fraction = qBound(0.0, index.data(TaskModel::FractionRole).toDouble(),
                                   1.0);
    const QString state = index.data(TaskModel::StateRole).toString();
    const QPalette& palette = option.palette;

    const QRectF groove = QRectF(option.rect).adjusted(4, 5, -4, -5);
    if (groove.width() <= 2 || groove.height() <= 2) return;
    const double radius = qMin(4.0, groove.height() / 2.0);

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);

    QColor edge = palette.color(QPalette::Mid);
    edge.setAlpha(140);
    painter->setPen(QPen(edge, 1.0));
    painter->setBrush(palette.color(QPalette::Base));
    painter->drawRoundedRect(groove, radius, radius);

    QColor fill = palette.color(QPalette::Highlight);
    if (state == QLatin1String("failed") || state == QLatin1String("cancelled"))
        fill = palette.color(QPalette::Disabled, QPalette::Highlight);
    else if (state == QLatin1String("paused"))
        fill.setAlpha(150);

    // A size the daemon has not learned yet is genuinely unknown, and a bar
    // sitting at 0% would say something false about it.
    const bool unknown = state == QLatin1String("probing") && fraction == 0.0;

    // Whole pixels. The label below is drawn twice against this boundary, and a
    // fractional edge leaves an antialiased seam through whichever digit happens
    // to straddle it.
    QRectF chunk = groove;
    chunk.setWidth(qRound(groove.width() * fraction));
    if (!unknown && chunk.width() > 0.5) {
        // Clipped to the groove's rounded outline, so a chunk narrower than the
        // corner radius cannot poke a square end out past the rounding.
        QPainterPath clip;
        clip.addRoundedRect(groove, radius, radius);
        painter->save();
        painter->setClipPath(clip);
        painter->setPen(Qt::NoPen);
        painter->setBrush(fill);
        painter->drawRoundedRect(chunk, radius, radius);
        painter->restore();
    }

    if (!unknown) {
        const QString text = QStringLiteral("%1%").arg(fraction * 100.0, 0, 'f', 1);

        // Drawn twice, clipped at the fill boundary: over the chunk in the
        // highlighted text colour and over the groove in the normal one. A
        // single colour for the whole label is unreadable against one side or
        // the other at some percentage, and which side depends on the theme.
        const int boundary = int(chunk.left() + chunk.width());
        const QRect full = option.rect;

        painter->setPen(palette.color(QPalette::HighlightedText));
        painter->setClipRect(QRect(full.left(), full.top(),
                                   boundary - full.left(), full.height()));
        painter->drawText(groove, Qt::AlignCenter, text);

        painter->setPen(palette.color(QPalette::Text));
        painter->setClipRect(QRect(boundary, full.top(),
                                   full.right() - boundary + 1, full.height()));
        painter->drawText(groove, Qt::AlignCenter, text);
    }

    painter->restore();
}

QSize ProgressDelegate::sizeHint(const QStyleOptionViewItem& option,
                                 const QModelIndex& index) const {
    QSize size = QStyledItemDelegate::sizeHint(option, index);
    if (index.column() == TaskModel::Progress) size.setWidth(qMax(size.width(), 140));
    size.setHeight(qMax(size.height(), 26));
    return size;
}

}  // namespace siphon::gui

#include "moc_progress_delegate.cpp"
