#include "gui/app_icon.h"

#include <QPainter>
#include <QPainterPath>
#include <QPixmap>

namespace siphon::gui {
namespace {

QImage render(int size, double progress) {
    QImage image(size, size, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);

    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing, true);

    const double s = size;
    const double inset = progress >= 0.0 ? s * 0.16 : s * 0.06;
    const QRectF body(inset, inset, s - 2 * inset, s - 2 * inset);

    // A rounded square in the accent blue the extension badge already uses, so
    // the two halves of the product look like one thing.
    QLinearGradient gradient(body.topLeft(), body.bottomRight());
    gradient.setColorAt(0.0, QColor(0x3b, 0x82, 0xf6));
    gradient.setColorAt(1.0, QColor(0x1d, 0x4e, 0xd8));
    p.setBrush(gradient);
    p.setPen(Qt::NoPen);
    p.drawRoundedRect(body, body.width() * 0.24, body.height() * 0.24);

    // A downward arrow: the one glyph every download manager has earned the
    // right to use without explaining itself.
    const double w = body.width();
    QPainterPath arrow;
    const QPointF c = body.center();
    const double stem = w * 0.09;
    const double top = body.top() + w * 0.20;
    const double headTop = body.top() + w * 0.48;
    const double tip = body.bottom() - w * 0.22;
    const double wing = w * 0.24;

    arrow.moveTo(c.x() - stem, top);
    arrow.lineTo(c.x() + stem, top);
    arrow.lineTo(c.x() + stem, headTop);
    arrow.lineTo(c.x() + wing, headTop);
    arrow.lineTo(c.x(), tip);
    arrow.lineTo(c.x() - wing, headTop);
    arrow.lineTo(c.x() - stem, headTop);
    arrow.closeSubpath();

    p.setBrush(Qt::white);
    p.drawPath(arrow);

    if (progress >= 0.0) {
        const double thickness = s * 0.10;
        QRectF ring(thickness / 2, thickness / 2, s - thickness, s - thickness);

        QPen track(QColor(255, 255, 255, 60), thickness, Qt::SolidLine, Qt::FlatCap);
        p.setBrush(Qt::NoBrush);
        p.setPen(track);
        p.drawEllipse(ring);

        QPen done(QColor(0x60, 0xa5, 0xfa), thickness, Qt::SolidLine, Qt::FlatCap);
        p.setPen(done);
        // Qt measures arcs in sixteenths of a degree, from three o'clock,
        // counter-clockwise. Starting at twelve and going the other way is what
        // makes it read as progress rather than as a clock running backwards.
        p.drawArc(ring, 90 * 16, int(-progress * 360.0 * 16));
    }

    return image;
}

}  // namespace

QIcon appIcon(double progress) {
    QIcon icon;
    for (int size : {16, 22, 24, 32, 48, 64, 128})
        icon.addPixmap(QPixmap::fromImage(render(size, progress)));
    return icon;
}

QImage appIconImage(int size, double progress) { return render(size, progress); }

}  // namespace siphon::gui
