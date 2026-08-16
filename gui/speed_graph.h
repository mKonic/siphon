#pragma once
// The transfer-rate history strip from IDM's download dialog.
//
// Its job is not precision -- the numbers are printed above it -- but showing
// whether the rate is steady, ramping, or collapsing. That is the one question a
// progress percentage cannot answer, and it is the question people actually open
// this window to ask.

#include <QVector>
#include <QWidget>

namespace siphon::gui {

class SpeedGraph : public QWidget {
    Q_OBJECT

public:
    explicit SpeedGraph(QWidget* parent = nullptr);

    void addSample(double bytesPerSec);
    void clear();
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QVector<double> m_samples;
    double m_peak = 0;
    // Progress arrives about twice a second, so this is a minute and a half of
    // history -- long enough to show a stall or a ramp, short enough that the
    // graph is full while the download is still interesting.
    static constexpr int kMaxSamples = 180;
};

}  // namespace siphon::gui
