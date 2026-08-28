#pragma once
// Talking to siphond, from the client side.
//
// The CLI needs this, the GUI will need exactly the same thing, and both need
// it to behave identically -- including the version handshake, which is the one
// piece every client is tempted to skip and the one piece whose absence turns a
// version skew into an unexplainable bug. So it lives here once.
//
// Not used by siphon-host: the relay never parses a message, it forwards bytes.

#include "core/platform/platform.h"

#include <nlohmann/json.hpp>
#include <functional>
#include <optional>
#include <string>

namespace siphon {

class Client {
public:
    ~Client();
    Client() = default;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Connects, then pings. A failed ping is a failed connect as far as the
    // caller is concerned -- a socket that accepts and then cannot answer is
    // not a usable daemon, and finding that out at the first real request means
    // finding it out somewhere less convenient.
    bool connect(const std::string& client_kind, std::string& error);

    // Send a request and wait for the matching reply. Event frames that arrive
    // in between (progress pushes) are handed to on_event if one was set, and
    // then skipped -- an event is not an answer, and a client that treated the
    // next frame as its reply would read a progress update as a result.
    std::optional<nlohmann::json> request(nlohmann::json req, std::string& error);

    // Set before subscribing. Called on the calling thread, from inside
    // request() or pump().
    void on_event(std::function<void(const nlohmann::json&)> handler) {
        m_on_event = std::move(handler);
    }

    // Block for one frame, dispatching it as an event. For a client that has
    // subscribed and has nothing to ask.
    bool pump(std::string& error);

    // The socket, for a client with its own event loop to watch. The CLI blocks
    // in pump() and never needs this; a GUI cannot block, so it arms a readiness
    // watcher on this and calls pump() only when there is a frame to read.
    //
    // Watching it is not the same as owning it: reading from this handle
    // directly would desynchronise the framing that request() depends on.
    //
    // Portability note: a Qt readiness watcher on this is a Linux-only trick.
    // The Windows endpoint is a named pipe, which QSocketNotifier cannot watch;
    // see design/porting-windows.md before using this from the desktop app on
    // that side.
    plat::Handle handle() const { return m_handle; }
    bool connected() const { return m_handle != plat::kInvalidHandle; }

    // What the daemon said about itself during connect().
    const nlohmann::json& daemon_info() const { return m_daemon_info; }
    // Empty unless the two halves disagree; already phrased for a human.
    const std::string& mismatch() const { return m_mismatch; }

private:
    plat::Handle m_handle = plat::kInvalidHandle;
    int m_next_id = 1;
    nlohmann::json m_daemon_info;
    std::string m_mismatch;
    std::function<void(const nlohmann::json&)> m_on_event;
};

}  // namespace siphon
