#pragma once
// The control endpoint the daemon listens on, and the clients' way to reach it.
//
// The endpoint is the only way into siphond. Everything that can ask it to write
// a file to disk -- the browser bridge, the CLI, the desktop app -- comes through
// here, so this is where the trust boundary is enforced: the endpoint is
// reachable only by the user siphond runs as, and every accepted connection has
// its peer checked anyway. Belt and braces, because the failure mode is "some
// other local process gets to choose a URL and a path on disk".
//
// Two implementations, one contract:
//
//   Linux    a unix socket in a 0700 directory, mode 0600, peer identity from
//            SO_PEERCRED. Usually handed over already bound by systemd.
//   Windows  a named pipe with an owner-only ACL, peer identity from the pipe's
//            client token. No socket activation exists, so the daemon binds its
//            own endpoint and clients start it themselves.
//
// The differences that leak through the contract are named on the members below;
// design/porting-windows.md has the ones that do not.

#include "core/platform/platform.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>

namespace siphon::ipc {

// A connection, plus -- when something went wrong -- why. Returning the reason
// as a string rather than an errno means the caller can log something a person
// can act on ("another siphond is already listening") instead of "EADDRINUSE".
struct SocketResult {
    plat::Handle handle = plat::kInvalidHandle;
    std::string error;
    bool ok() const { return handle != plat::kInvalidHandle; }
};

// Bind and listen at `endpoint`.
//
// On Linux that creates the parent directory 0700 and removes a stale socket
// left by a crash -- but only after confirming nothing is listening on it, since
// unlinking a live socket would silently steal a running daemon's clients.
// Windows named pipes have no such stale state: the name disappears with the
// process that held it, and a second bind fails outright.
SocketResult listen_at(const std::string& endpoint);

// Connect to `endpoint`. `start_daemon` asks the system to start siphond first
// when nothing answers -- systemd on Linux, a direct spawn on Windows, both
// behind plat::request_daemon_start().
SocketResult connect_to(const std::string& endpoint, bool start_daemon = true);

// An opaque stamp identifying whatever is at `endpoint` right now. Taken
// immediately after binding and kept, so that a later removal can tell "the
// socket I bound" from "a different socket that has since taken this path".
// 0 when there is nothing there, and 0 on Windows, where the question does not
// arise.
//
// Deliberately not the bound descriptor's own identity: fstat() on a bound unix
// socket reports its sockfs inode, which has nothing to do with the directory
// entry, so comparing those never matches and the check silently degrades into
// "never remove anything". That was the first version of this and it left a
// stale socket behind after every clean stop.
uint64_t endpoint_stamp(const std::string& endpoint);

// Remove the endpoint a daemon created -- but only if what is there now still
// matches `stamp`.
//
// Not an unconditional unlink, and the difference is not theoretical. It was
// found by running it: a siphond started by hand owns its socket, and while it
// was running `systemctl --user enable --now siphond.socket` bound a *second*
// socket at the same path, orphaning the first. Stopping the first one then
// unlinked the path -- deleting systemd's live socket. Every client afterwards
// got ENOENT from a daemon that was running and healthy, which points at
// nothing.
//
// A no-op on Windows, where the endpoint is a pipe name that disappears with
// its last handle: nothing to remove, and nothing to remove by mistake.
void remove_endpoint_if_ours(const std::string& endpoint, uint64_t stamp);

// Is the peer on the other end of `conn` the same user this process runs as?
// The daemon refuses every connection for which this is false.
//
// Deliberately a yes/no rather than an identity: a uid means nothing on Windows
// and a SID means nothing on Linux, and no caller wants the answer for any
// purpose except this comparison.
bool peer_is_self(plat::Handle conn);

// The daemon's accept loop, as one object.
//
// It exists because the loop is where the two platforms differ most, and
// because what it waits on is not just "a client connected". It is three things
// at once -- a client, a shutdown request, and a timeout that drives the
// idle-exit clock -- and on both systems those must be waited on together. A
// flag checked between blocking calls is checked a microsecond too early or too
// late; Linux gets the signals through a signalfd and Windows through an event,
// and either way it is one wait.
class Listener {
public:
    enum class Event {
        Client,    // a connection is waiting; call accept()
        Stop,      // SIGTERM/SIGINT, or the Windows console/service equivalent
        Timeout,   // nothing happened before the timeout elapsed
        Error,     // the wait itself failed; the caller should give up
    };

    // Takes the endpoint systemd already bound if there is one, and binds
    // `endpoint` itself otherwise. Doing our own bind when systemd holds the
    // socket would create a second one at the same path and orphan every client
    // queued on the first.
    static std::expected<std::unique_ptr<Listener>, std::string> create(
        const std::string& endpoint);
    ~Listener();

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    // Negative timeout waits forever.
    Event wait(std::chrono::milliseconds timeout);

    // Accept one connection, after Event::Client. A peer that is not this user
    // is refused here rather than by the caller -- there is exactly one right
    // answer and no reason to let a caller get it wrong.
    //
    // Returns an unset handle with an empty error for a connection that was
    // refused or an accept that was interrupted. Both are ordinary and the loop
    // should simply carry on.
    SocketResult accept();

    // False when systemd handed the socket over. Two policies hang off it: only
    // a self-bound endpoint may be removed on exit (systemd's must outlive the
    // daemon or activation stops working), and only a self-bound daemon stays
    // resident when idle, because nothing else would restart it.
    bool owns_endpoint() const { return m_owns_endpoint; }

private:
    Listener() = default;

    plat::Handle m_listen = plat::kInvalidHandle;
    plat::Handle m_stop = plat::kInvalidHandle;   // signalfd; an event on Windows
    std::string m_endpoint;
    uint64_t m_stamp = 0;                         // what we bound; see above
    bool m_owns_endpoint = false;
};

}  // namespace siphon::ipc
