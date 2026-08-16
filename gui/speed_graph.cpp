#include "gui/speed_graph.h"

#include "gui/task_info.h"

#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>

namespace siphon::gui {

SpeedGraph::SpeedGraph(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent, false);
}

void SpeedGraph::addSample(double bytesPerSec) {
    m_samples.push_back(qMax(0.0, bytesPerSec));
    while (m_samples.size() > kMaxSamples) m_samples.removeFirst();

    // The peak is recomputed rather than only raised, so a burst at the start
    // does not flatten the rest of the graph for the whole download.
    m_peak = 0;
    for (double v : m_samples) m_peak = qMax(m_peak, v);
    update();
}

void SpeedGraph::clear() {
    m_samples.clear();
    m_peak = 0;
    update();
}

QSize SpeedGraph::sizeHint() const { return {320, 90}; }
QSize SpeedGraph::minimumSizeHint() const { return {120, 60}; }

void SpeedGraph::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF area = rect().adjusted(0.5, 0.5, -0.5, -0.5);
    const QColor line = palette().color(QPalette::Highlight);
    const QColor text = palette().color(QPalette::PlaceholderText);

    p.setPen(Qt::NoPen);
    p.setBrush(palette().color(QPalette::Base));
    p.drawRoundedRect(area, 4, 4);

    // Gridlines, quartered. Four is enough to read a level off and few enough to
    // stay out of the way of the curve.
    QPen grid(text, 1.0, Qt::DotLine);
    p.setPen(grid);
    for (int i = 1; i < 4; ++i) {
        const double y = area.top() + area.height() * i / 4.0;
        p.drawLine(QPointF(area.left(), y), QPointF(area.right(), y));
    }

    if (m_samples.isEmpty() || m_peak <= 0) {
        p.setPen(text);
        p.drawText(area, Qt::AlignCenter, tr("no transfer yet"));
        return;
    }

    // Headroom above the peak, so the busiest moment is not drawn flush against
    // the top edge where it reads as clipped.
    const double scale = m_peak * 1.15;
    // The curve spans the full width while the buffer is filling, then the step
    // freezes and the history scrolls. A fixed step from the start is more
    // honest about the time axis and useless in practice: at two samples a
    // second it leaves the graph 90% empty for the first minute and a half, and
    // plenty of downloads do not last that long.
    const int span = qMax(1, qMin(int(m_samples.size()) - 1, kMaxSamples - 1));
    const double step = area.width() / double(span);
    const double x0 = area.left();

    QPainterPath curve;
    for (int i = 0; i < m_samples.size(); ++i) {
        const double x = x0 + step * i;
        const double y = area.bottom() - (m_samples[i] / scale) * area.height();
        if (i == 0) curve.moveTo(x, y);
        else curve.lineTo(x, y);
    }

    QPainterPath filled = curve;
    filled.lineTo(x0 + step * (m_samples.size() - 1), area.bottom());
    filled.lineTo(x0, area.bottom());
    filled.closeSubpath();

    QLinearGradient gradient(0, area.top(), 0, area.bottom());
    QColor top = line; top.setAlpha(110);
    QColor bottom = line; bottom.setAlpha(10);
    gradient.setColorAt(0.0, top);
    gradient.setColorAt(1.0, bottom);

    p.setPen(Qt::NoPen);
    p.setBrush(gradient);
    p.drawPath(filled);

    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(line, 1.6));
    p.drawPath(curve);

    p.setPen(text);
    p.drawText(area.adjusted(6, 3, -6, 0), Qt::AlignLeft | Qt::AlignTop,
               tr("peak %1").arg(humanRate(m_peak)));
}

}  // namespace siphon::gui

#include "moc_speed_graph.cpp"
