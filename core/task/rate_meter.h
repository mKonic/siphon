#pragma once
// Turns a running byte counter into a speed somebody can read.
//
// The raw thing -- bytes since the last tick, divided by the tick -- is not it.
// Several connections write in bursts, a segment finishing takes its share away
// for a moment, and a curl buffer flush lands wherever it lands, so consecutive
// samples of a perfectly steady download differ by a factor of two. An ETA
// divided by one of those jumps between twenty and thirty minutes while nothing
// about the download has changed.
//
// So the reported number is smoothed, which is what every other downloader
// does: curl reports a rolling window rather than an instant, wget keeps an
// exponential average, aria2 a moving one. Exponential is the one that needs no
// history buffer, and it is the one taken here.
//
// The weight comes from the time that actually elapsed rather than from an
// assumption that the tick landed on schedule, so a late tick counts for
// proportionally more instead of being quietly under-weighted.

#include <chrono>
#include <cmath>
#include <cstdint>

namespace siphon::task {

class RateMeter {
public:
    // The time to cover ~63% of a step change. Short enough that a stall or a
    // pause shows up almost at once, long enough to flatten the per-sample
    // noise.
    static constexpr double kSmoothingSeconds = 3.0;

    // Below this a sample is mostly quantisation of the tick itself.
    static constexpr double kMinSampleSeconds = 0.5;

    explicit RateMeter(double smoothing_seconds = kSmoothingSeconds)
        : m_smoothing(smoothing_seconds > 0 ? smoothing_seconds : kSmoothingSeconds) {}

    // Start counting from here. Call before the first sample so the first
    // interval is measured against a real baseline rather than against zero.
    void start(int64_t total_bytes, std::chrono::steady_clock::time_point now) {
        m_last_bytes = total_bytes;
        m_last_tick = now;
        m_rate = 0.0;
        m_seeded = false;
    }

    // Feed the total transferred so far. Returns true when enough time had
    // passed to take a sample, which is the only time rate() changes.
    bool sample(int64_t total_bytes, std::chrono::steady_clock::time_point now) {
        const double secs = std::chrono::duration<double>(now - m_last_tick).count();
        if (secs < kMinSampleSeconds) return false;

        const double instant = double(total_bytes - m_last_bytes) / secs;
        if (m_seeded) {
            const double weight = 1.0 - std::exp(-secs / m_smoothing);
            m_rate += weight * (instant - m_rate);
        } else {
            // Seeded from the first sample instead of climbing out of zero, so
            // a download does not spend its first seconds under-reporting.
            m_rate = instant;
            m_seeded = true;
        }

        m_last_bytes = total_bytes;
        m_last_tick = now;
        return true;
    }

    double rate() const { return m_rate; }

    // Nothing is moving any more. A stopped task that still reports its last
    // speed is a number that will never be updated again.
    void stop() {
        m_rate = 0.0;
        m_seeded = false;
    }

private:
    double m_smoothing;
    double m_rate = 0.0;
    int64_t m_last_bytes = 0;
    std::chrono::steady_clock::time_point m_last_tick{};
    bool m_seeded = false;
};

}  // namespace siphon::task
