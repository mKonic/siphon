#include "core/task/tuner.h"

#include "core/log.h"

#include <algorithm>
#include <format>
#include <map>
#include <mutex>

namespace siphon::task {

namespace {

// How long a probe gets before it is judged a failure, in ticks. The caller
// ticks every couple of seconds, so this is several seconds of real transfer --
// long enough for a new connection to get out of TCP slow-start on a path with
// a couple of hundred milliseconds of round trip. Judging sooner is what made
// the first version stop at three: the connection had not finished opening its
// window when it was measured and was blamed for the result.
//
// A probe that has *already* paid is accepted on whatever tick it does so, so
// this is a deadline for the ambiguous case, not a fixed delay on every step.
constexpr int kJudgeTicks = 4;

// How long to sit at a plateau before probing again, and the ceiling on that
// wait. A plateau is a measurement, and measurements of a network are provably
// temporary -- the competing download finishes, the CDN node changes, the
// congested hop clears. Re-probing costs one connection for a few seconds;
// being wrong for the rest of a ten-minute download costs the whole download.
constexpr int kFirstReprobeTicks = 8;
constexpr int kMaxReprobeTicks = 120;

}  // namespace

ConnectionTuner::ConnectionTuner(int start, double min_gain)
    : m_min_gain(min_gain),
      m_desired(std::max(1, start)),
      m_best_connections(std::max(1, start)) {}

void ConnectionTuner::settle(int connections, std::string because) {
    m_phase = Phase::Settled;
    m_ticks_in_phase = 0;
    m_step = 1;
    // Fall back to the best point actually measured, not to one below where we
    // are: a probe that doubled 8 to 16 has to come back to 8.
    m_ceiling = m_best_connections > 0 ? m_best_connections : std::max(1, connections);
    m_desired = m_ceiling;
    m_reprobe_wait = m_reprobe_wait == 0 ? kFirstReprobeTicks
                                         : std::min(m_reprobe_wait * 2, kMaxReprobeTicks);
    m_reprobe_after = m_reprobe_wait;
    m_stopped_because = std::move(because);
    LOG_DEBUG("connection ramp settled at {}: {}", m_ceiling, m_stopped_because);
}

ConnectionTuner::Action ConnectionTuner::tick(double rate, int connections, bool settled) {
    if (m_phase == Phase::Blocked) return Action::Hold;
    if (!settled) return Action::Hold;

    if (rate > m_best_rate) {
        m_best_rate = rate;
        m_best_connections = connections;
    }

    switch (m_phase) {
        case Phase::Blocked:
            return Action::Hold;

        case Phase::Settled: {
            if (++m_ticks_in_phase < m_reprobe_after) {
                // Nudge the caller back to the plateau if something else moved
                // the count -- a connection that died, say.
                if (connections > m_desired) return Action::Remove;
                if (connections < m_desired) return Action::Add;
                return Action::Hold;
            }
            // Time to find out whether the plateau is still there.
            m_phase = Phase::Climb;
            m_ticks_in_phase = 0;
            [[fallthrough]];
        }

        case Phase::Climb: {
            m_baseline_rate = rate;
            m_baseline_connections = connections;
            m_desired = connections + std::max(1, m_step);
            m_phase = Phase::Judge;
            m_ticks_in_phase = 0;
            return Action::Add;
        }

        case Phase::Judge: {
            ++m_ticks_in_phase;
            const double required = m_baseline_rate * (1.0 + m_min_gain);

            // Accepted the moment it is clearly paying. Waiting out the full
            // deadline on a server that answered immediately is how a ramp that
            // *works* still takes longer than the download it is tuning.
            if (m_baseline_rate <= 0 || rate >= required) {
                // Double the next probe while doubling keeps working. Against a
                // per-connection limit the useful count is often eight or
                // sixteen, and one-at-a-time never gets there in time.
                m_step = std::max(1, m_desired - m_baseline_connections) * 2;
                m_phase = Phase::Climb;
                m_ticks_in_phase = 0;
                m_reprobe_wait = 0;   // it is still climbing; not a plateau
                return Action::Add;   // Climb will set the new target next tick
            }

            if (m_ticks_in_phase < kJudgeTicks) return Action::Hold;

            settle(connections,
                   std::format("going from {} to {} connections moved {:.0f} KiB/s to "
                               "{:.0f} KiB/s, under the {:.0f}% worth keeping",
                               m_baseline_connections, m_desired,
                               m_baseline_rate / 1024.0, rate / 1024.0,
                               m_min_gain * 100));
            return connections > m_desired ? Action::Remove : Action::Hold;
        }
    }
    return Action::Hold;
}

void ConnectionTuner::throttled(int connections) {
    // An instruction, not a measurement. Back off below where we are and stop
    // ramping for good -- a server saying 429 will not be persuaded by another
    // connection, and continuing to probe is how a download gets an IP banned.
    // Unlike a plateau this is never re-probed.
    m_phase = Phase::Blocked;
    m_ceiling = std::max(1, connections - 1);
    m_desired = m_ceiling;
    m_stopped_because = std::format("the server pushed back (429/503) at {} connections",
                                    connections);
    LOG_INFO("backing off to {} connections: {}", m_ceiling, m_stopped_because);
}

void ConnectionTuner::cannot_split() {
    m_phase = Phase::Blocked;
    if (m_ceiling == 0) m_ceiling = m_best_connections;
    m_desired = m_ceiling > 0 ? m_ceiling : m_desired;
    if (m_stopped_because.empty())
        m_stopped_because = "the remaining pieces are too small to divide further";
}

std::string ConnectionTuner::summary() const {
    if (m_stopped_because.empty())
        return std::format("still ramping (best {:.0f} KiB/s at {} connections)",
                           m_best_rate / 1024.0, m_best_connections);
    return m_stopped_because;
}

// A `Judge` phase that has not been given a rate for a while is indistinguishable
// from one whose probe never connected, so `ramping()` deliberately reports true
// there: the caller is still holding the extra connections it was told to open.

namespace host_limits {
namespace {
std::mutex g_mutex;
std::map<std::string, int> g_ceilings;
}  // namespace

void remember(const std::string& host, int ceiling) {
    if (host.empty() || ceiling <= 0) return;
    std::lock_guard lk(g_mutex);
    g_ceilings[host] = ceiling;
}

int recall(const std::string& host) {
    if (host.empty()) return 0;
    std::lock_guard lk(g_mutex);
    const auto it = g_ceilings.find(host);
    return it == g_ceilings.end() ? 0 : it->second;
}

void forget_all() {
    std::lock_guard lk(g_mutex);
    g_ceilings.clear();
}
}  // namespace host_limits

std::string host_of(const std::string& url) {
    const auto scheme = url.find("//");
    if (scheme == std::string::npos) return {};
    const size_t start = scheme + 2;
    const size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos
                                                                       : end - start);
    // Strip userinfo and port: the limit belongs to the host, not to a
    // particular credential or a particular port on it.
    if (const auto at = authority.find('@'); at != std::string::npos)
        authority = authority.substr(at + 1);
    // A bracketed IPv6 literal is full of colons, so the port separator is only
    // the one *after* the closing bracket. Using rfind(':') unconditionally
    // would truncate `[2001:db8::1]` to `[2001:db8:`.
    if (const auto bracket = authority.rfind(']'); bracket != std::string::npos) {
        if (const auto colon = authority.find(':', bracket); colon != std::string::npos)
            authority = authority.substr(0, colon);
    } else if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
        authority = authority.substr(0, colon);
    }
    return authority;
}

}  // namespace siphon::task
