#pragma once
// How many connections to actually open.
//
// The right number is not a constant. It is a property of the server and the
// link, and the two disagree constantly: a CDN with a per-connection rate limit
// rewards eight connections, a nearby origin on a fast link is saturated by
// two, and a host that starts answering 429 wants fewer than it was giving you
// a minute ago. The predecessor hardcoded eight and asked the user to change
// it, which is a way of asking the user to measure something the program is
// standing right next to.
//
// So it is measured. Add a connection, watch what happens to the aggregate
// rate, and keep the connection only if it paid for itself.
//
// --- there is no maximum ----------------------------------------------------
//
// Deliberately no `kMaxConnections`. The ramp stops when one of two real things
// happens: the measured gain from the last connection falls below the
// threshold, or the segment map refuses to split any further because the
// remaining pieces would be smaller than min_split. Both are properties of the
// situation. A fixed ceiling would be a number someone invented, and on the day
// it mattered it would be wrong in whichever direction was inconvenient.

#include <cstdint>
#include <string>

namespace siphon::task {

class ConnectionTuner {
public:
    enum class Action { Hold, Add, Remove };

    // `start` is where the ramp begins. `min_gain` is the fraction of extra
    // throughput a new connection must produce to be worth keeping -- 0.15
    // means a connection has to buy at least 15% more, which is comfortably
    // above measurement noise on a real link and low enough that a genuinely
    // per-connection-limited server keeps ramping.
    explicit ConnectionTuner(int start = 1, double min_gain = 0.15);

    // Call on a timer with the current aggregate rate and connection count.
    // `settled` should be false while a connection is still spinning up, since
    // a rate measured mid-handshake is not the rate that connection will give.
    Action tick(double rate_bytes_per_sec, int connections, bool settled = true);

    // The server pushed back (429, 503, or a Retry-After). This is not a
    // measurement, it is an instruction, so it overrides the ramp immediately
    // and permanently for this download.
    void throttled(int connections);

    // The map cannot split any further. Not a failure -- it is the file telling
    // us how many pieces it has -- so the ramp simply stops.
    void cannot_split();

    int ceiling() const { return m_ceiling; }
    bool ramping() const { return m_ramping; }
    // What the ramp concluded, for the log and for the per-host memory.
    std::string summary() const;

private:
    double m_min_gain;
    double m_rate_before_add = 0;
    int m_connections_before_add = 0;
    bool m_pending_add = false;   // an Add was issued and is being judged
    bool m_ramping = true;
    int m_ceiling = 0;            // 0 = none found
    int m_best_connections = 0;
    double m_best_rate = 0;
    int m_ticks_since_add = 0;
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
