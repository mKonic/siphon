#pragma once
// How many connections to actually open.
//
// The right number is not a constant. It is a property of the server and the
// link, and the two disagree constantly: a CDN with a per-connection rate limit
// rewards sixteen connections, a nearby origin on a fast link is saturated by
// two, and a host that starts answering 429 wants fewer than it was giving you
// a minute ago. The predecessor hardcoded eight and asked the user to change
// it, which is a way of asking the user to measure something the program is
// standing right next to.
//
// So it is measured. Change the connection count, watch what happens to the
// aggregate rate, and keep the change only if it paid for itself.
//
// --- there is no maximum ----------------------------------------------------
//
// Deliberately no `kMaxConnections`. The ramp stops when one of three real
// things happens: the server pushes back, the segment map refuses to split any
// further because the remaining pieces would be smaller than min_split, or the
// measurement says more connections stopped helping. All three are properties
// of the situation. A fixed ceiling would be a number someone invented, and on
// the day it mattered it would be wrong in whichever direction was
// inconvenient.
//
// --- what the first version got wrong ---------------------------------------
//
// Worth writing down, because all three faults produced the same symptom -- a
// 1 GB download sitting at three connections and 2.7 MiB/s on a host that gave
// 26 MiB/s across eight -- and none of them looked like a bug from outside.
//
//   1. **One bad sample ended the ramp for the whole download.** A plateau set
//      `ramping = false` permanently. A decision made in the first ten seconds
//      then governed the next ten minutes. A plateau is now provisional: the
//      tuner settles, waits, and probes again, with the wait growing each time
//      it is proved right.
//   2. **It judged a new connection before TCP had finished slow-start.** Four
//      seconds is not enough on a high-latency path; the connection was still
//      opening its congestion window when it was measured, contributed almost
//      nothing, and was blamed for it. It now gets a real window, and it is
//      accepted early only when it has *already* clearly paid.
//   3. **It climbed one connection at a time.** Against a per-connection limit
//      the useful count is often eight or sixteen, and reaching sixteen one
//      step at a time takes longer than the download. The probe now doubles
//      while doubling keeps working, so the count converges in log time and
//      falls back to the best measured point when it overshoots.

#include <cstdint>
#include <string>

namespace siphon::task {

class ConnectionTuner {
public:
    enum class Action { Hold, Add, Remove };

    // `start` is where the ramp begins. `min_gain` is the fraction of extra
    // throughput a change must produce to be worth keeping -- 0.15 means it has
    // to buy at least 15% more, which is comfortably above measurement noise on
    // a real link and low enough that a genuinely per-connection-limited server
    // keeps ramping.
    explicit ConnectionTuner(int start = 1, double min_gain = 0.15);

    // Call on a timer with the aggregate rate **averaged over the interval
    // since the last call** -- not an instantaneous sample. The difference is
    // not pedantry: a half-second spot reading of a TCP flow varies by more
    // than min_gain on its own, so comparing two of them is a coin toss, and
    // the coin decided how fast the whole download went.
    //
    // `settled` should be false while a connection is still spinning up.
    Action tick(double rate_bytes_per_sec, int connections, bool settled = true);

    // How many connections the tuner wants open right now. The caller moves
    // toward this rather than stepping by one, because the probe doubles: an
    // overshoot from 8 to 16 has to fall back to 8, not to 15.
    int desired() const { return m_desired; }

    // The server pushed back (429, 503, or a Retry-After). This is not a
    // measurement, it is an instruction, so it overrides the ramp immediately
    // and permanently for this download -- including the periodic re-probe,
    // which must never talk a throttled download back up.
    void throttled(int connections);

    // The map cannot split any further. Not a failure -- it is the file telling
    // us how many pieces it has -- so the ramp simply stops.
    void cannot_split();

    int ceiling() const { return m_ceiling; }
    // Whether it is actively climbing. False while settled at a plateau, and a
    // re-probe turns it back on -- so this answers "is it changing things right
    // now", not "is it finished".
    bool ramping() const { return m_phase == Phase::Climb || m_phase == Phase::Judge; }
    // What the ramp concluded, for the log and for the per-host memory.
    std::string summary() const;

private:
    enum class Phase {
        Climb,     // ready to probe a bigger number
        Judge,     // a probe is out and is being measured
        Settled,   // plateau found; waiting before probing again
        Blocked,   // 429, or the file cannot be split: permanent
    };

    void settle(int connections, std::string because);

    double m_min_gain;
    Phase m_phase = Phase::Climb;

    int m_desired = 1;
    int m_step = 1;                 // how many to add on the next probe
    double m_baseline_rate = 0;     // rate before the probe went out
    int m_baseline_connections = 0;

    int m_ticks_in_phase = 0;
    int m_reprobe_after = 0;        // ticks to wait in Settled
    int m_reprobe_wait = 0;         // grows each time a re-probe fails

    int m_ceiling = 0;              // 0 = none found
    int m_best_connections = 0;
    double m_best_rate = 0;
    std::string m_stopped_because;
};

// What previous downloads learned about a host, so the ramp does not start from
// scratch every time. In-process for now -- surviving a daemon restart is part
// of the persistence item, and a wrong remembered value is worse than none.
namespace host_limits {
void remember(const std::string& host, int ceiling);
int recall(const std::string& host);   // 0 when nothing is known
void forget_all();                     // tests
}  // namespace host_limits

// The host part of a URL, for keying the above. Empty when it cannot be found.
std::string host_of(const std::string& url);

}  // namespace siphon::task
