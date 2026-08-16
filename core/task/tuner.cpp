#include "core/task/tuner.h"

#include "core/log.h"

#include <algorithm>
#include <format>
#include <map>
#include <mutex>

namespace siphon::task {

ConnectionTuner::ConnectionTuner(int start, double min_gain)
    : m_min_gain(min_gain), m_best_connections(std::max(1, start)) {}

ConnectionTuner::Action ConnectionTuner::tick(double rate, int connections, bool settled) {
    if (!m_ramping) return Action::Hold;
    if (!settled) return Action::Hold;

    if (m_pending_add) {
        // Give the new connection a tick to actually get going. A rate sampled
        // during a TLS handshake says nothing about what that connection will
        // deliver, and acting on it would make the ramp stop at two every time.
        if (++m_ticks_since_add < 2) return Action::Hold;

        m_pending_add = false;
        m_ticks_since_add = 0;

        const double required = m_rate_before_add * (1.0 + m_min_gain);
        if (rate >= required || m_rate_before_add <= 0) {
            // It paid for itself. Remember the best point seen and try another.
            if (rate > m_best_rate) {
                m_best_rate = rate;
                m_best_connections = connections;
            }
            m_rate_before_add = rate;
            m_connections_before_add = connections;
            m_pending_add = true;
            return Action::Add;
        }

        // The last connection did not pay. That is the plateau, and it is the
        // answer -- not a reason to keep trying, since the next one will not do
        // better against the same limit.
        m_ramping = false;
        m_ceiling = m_connections_before_add > 0 ? m_connections_before_add : connections;
        m_stopped_because = std::format(
            "adding a connection moved {:.0f} KiB/s to {:.0f} KiB/s, under the {:.0f}% "
            "worth keeping", m_rate_before_add / 1024.0, rate / 1024.0, m_min_gain * 100);
        LOG_DEBUG("connection ramp stopped at {}: {}", m_ceiling, m_stopped_because);
        return connections > m_ceiling ? Action::Remove : Action::Hold;
    }

    // First measurement, or the tick after a Hold: try one more.
    m_rate_before_add = rate;
    m_connections_before_add = connections;
    m_pending_add = true;
    m_ticks_since_add = 0;
    if (rate > m_best_rate) {
        m_best_rate = rate;
        m_best_connections = connections;
    }
    return Action::Add;
}

void ConnectionTuner::throttled(int connections) {
    // An instruction, not a measurement. Back off below where we are and stop
    // ramping for good -- a server saying 429 will not be persuaded by another
    // connection, and continuing to probe is how a download gets an IP banned.
    m_ramping = false;
    m_pending_add = false;
    m_ceiling = std::max(1, connections - 1);
    m_stopped_because = std::format("the server pushed back (429/503) at {} connections",
                                    connections);
    LOG_INFO("backing off to {} connections: {}", m_ceiling, m_stopped_because);
}

void ConnectionTuner::cannot_split() {
    m_ramping = false;
    m_pending_add = false;
    if (m_stopped_because.empty())
        m_stopped_because = "the remaining pieces are too small to divide further";
}

std::string ConnectionTuner::summary() const {
    if (m_stopped_because.empty())
        return std::format("still ramping (best {:.0f} KiB/s at {} connections)",
                           m_best_rate / 1024.0, m_best_connections);
    return m_stopped_because;
}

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
