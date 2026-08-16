#pragma once
// Unix-socket plumbing for the daemon and its clients.
//
// The socket is the only way into siphond. Everything that can ask it to write
// a file to disk -- the browser bridge, the CLI, a later GUI -- comes through
// here, so this is where the trust boundary is enforced: the socket lives in a
// directory only this uid can enter, is created 0600, and every accepted
// connection has its peer credentials checked anyway. Belt and braces, because
// the failure mode is "some other local process gets to choose a URL and a path
// on disk".

#include <string>

namespace siphon::ipc {

// A socket fd plus, when something went wrong, why. Returning the reason as a
// string rather than an errno means the caller can log something a person can
// act on ("another siphond is already listening") instead of "EADDRINUSE".
struct SocketResult {
    int fd = -1;
    std::string error;
    bool ok() const { return fd >= 0; }
};

// systemd hands an already-bound listening socket on fd 3 when the unit is
// socket-activated. Taking it is what makes "first client connection starts the
// daemon" work with no race: systemd owns the socket across the daemon's whole
// lifetime, so a client connecting while siphond is still starting is queued by
// the kernel rather than refused.
//
// Returns -1 when this process was not socket-activated, which is the normal
// case for `siphond` run by hand.
int systemd_listen_fd();

// Bind and listen at `path`, creating its parent directory 0700. Removes a
// stale socket left by a crash, but only after confirming nothing is listening
// on it -- unlinking a live socket would silently steal a running daemon's
// clients.
SocketResult listen_at(const std::string& path);

// Connect to `path`. `start_daemon` asks systemd to start siphond.service first
// when the connection is refused, which covers the case where the units are
// installed but the socket unit is not enabled.
SocketResult connect_to(const std::string& path, bool start_daemon = true);

// Peer uid from SO_PEERCRED, or (uid_t)-1 if it cannot be determined. The
// daemon refuses any connection whose peer is not the uid it runs as.
unsigned peer_uid(int fd);

}  // namespace siphon::ipc
