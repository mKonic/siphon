// The Linux half of core/ipc.h: a unix socket, optionally handed over already
// bound by systemd. See that header for the contract.

#include "core/ipc.h"
#include "core/log.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>

#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace siphon::ipc {
namespace {

// sun_path is a fixed 108-byte array; a path that does not fit is silently
// truncated by a naive strcpy and then binds somewhere unintended.
bool fill_addr(sockaddr_un& addr, const std::string& path, std::string& err) {
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        err = std::format("socket path too long ({} bytes, max {}): {}",
                          path.size(), sizeof(addr.sun_path) - 1, path);
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    return true;
}

// Is anything actually listening there? A connect that succeeds says yes; a
// refusal says the file is a leftover. This is the check that makes removing a
// stale socket safe -- without it, starting a second siphond would unlink the
// first one's socket and leave it listening on a path no client can reach.
bool someone_listening(const std::string& path) {
    sockaddr_un addr{};
    std::string ignored;
    if (!fill_addr(addr, path, ignored)) return false;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    bool live = ::connect(fd, (sockaddr*)&addr, sizeof(addr)) == 0;
    ::close(fd);
    return live;
}

// systemd hands an already-bound listening socket on fd 3 when the unit is
// socket-activated. Taking it is what makes "first client connection starts the
// daemon" work with no race: systemd owns the socket across the daemon's whole
// lifetime, so a client connecting while siphond is still starting is queued by
// the kernel rather than refused.
//
// Returns -1 when this process was not socket-activated, which is the normal
// case for `siphond` run by hand.
int systemd_listen_fd() {
    const char* pid_s = std::getenv("LISTEN_PID");
    const char* fds_s = std::getenv("LISTEN_FDS");
    if (!pid_s || !fds_s) return -1;

    // LISTEN_PID guards against inheriting these variables through a fork into
    // a child that was never handed the socket.
    if (std::atoi(pid_s) != (int)::getpid()) return -1;
    if (std::atoi(fds_s) < 1) return -1;

    constexpr int kSdListenFdsStart = 3;  // 0,1,2 are stdio
    // systemd does not set CLOEXEC on the fds it passes, and this one must not
    // survive into any subprocess the daemon spawns later.
    int flags = ::fcntl(kSdListenFdsStart, F_GETFD);
    if (flags >= 0) ::fcntl(kSdListenFdsStart, F_SETFD, flags | FD_CLOEXEC);

    LOG_INFO("socket-activated by systemd (fd {})", kSdListenFdsStart);
    return kSdListenFdsStart;
}

// SIGTERM and SIGINT arrive through a file descriptor instead of a handler, so
// the accept loop can wait on "a client connected" and "time to stop" with one
// poll() and no flag that might be checked a microsecond too early.
int make_signal_fd() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0) return -1;
    return signalfd(-1, &mask, SFD_CLOEXEC);
}

}  // namespace

SocketResult listen_at(const std::string& path) {
    SocketResult r;

    const auto dir = std::filesystem::path(path).parent_path();
    // 0700: the socket's real protection is that nothing else can enter the
    // directory. The mode on the socket itself is secondary and is not honoured
    // on every kernel/filesystem combination.
    if (auto made = plat::create_private_dir(dir); !made) {
        r.error = made.error();
        return r;
    }

    if (std::filesystem::exists(path)) {
        if (someone_listening(path)) {
            r.error = std::format("another siphond is already listening on {}", path);
            return r;
        }
        LOG_WARN("removing stale socket {} (nothing listening)", path);
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    sockaddr_un addr{};
    if (!fill_addr(addr, path, r.error)) return r;

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        r.error = std::format("socket(): {}", std::strerror(errno));
        return r;
    }

    // Create 0600 regardless of the ambient umask.
    mode_t old_umask = ::umask(0177);
    int rc = ::bind(fd, (sockaddr*)&addr, sizeof(addr));
    ::umask(old_umask);

    if (rc < 0) {
        r.error = std::format("bind({}): {}", path, std::strerror(errno));
        ::close(fd);
        return r;
    }
    if (::listen(fd, 16) < 0) {
        r.error = std::format("listen({}): {}", path, std::strerror(errno));
        ::close(fd);
        return r;
    }

    r.handle = fd;
    return r;
}

SocketResult connect_to(const std::string& path, bool start_daemon) {
    SocketResult r;
    sockaddr_un addr{};
    if (!fill_addr(addr, path, r.error)) return r;

    for (int attempt = 0; attempt < 2; ++attempt) {
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            r.error = std::format("socket(): {}", std::strerror(errno));
            return r;
        }
        if (::connect(fd, (sockaddr*)&addr, sizeof(addr)) == 0) {
            r.handle = fd;
            return r;
        }
        const int saved = errno;
        ::close(fd);

        // One retry, and only after asking the system to start the daemon. If
        // the socket unit is enabled this branch is never reached -- the kernel
        // queues the connection and systemd starts siphond underneath it.
        if (!start_daemon || attempt == 1) {
            r.error = std::format(
                "cannot reach siphond at {}: {}{}", path, std::strerror(saved),
                saved == ENOENT || saved == ECONNREFUSED
                    ? " (is it installed? try: systemctl --user start siphond)"
                    : "");
            return r;
        }
        LOG_DEBUG("no daemon at {}, asking the system to start it", path);
        plat::request_daemon_start();
    }
    return r;
}

uint64_t endpoint_stamp(const std::string& endpoint) {
    struct stat st{};
    if (::stat(endpoint.c_str(), &st) != 0) return 0;
    // Device and inode together identify a file uniquely on a machine. Mixed
    // rather than concatenated only because the result has to fit in one value;
    // it is compared for equality and never interpreted.
    uint64_t stamp = (uint64_t)st.st_dev * 1099511628211ull ^ (uint64_t)st.st_ino;
    return stamp ? stamp : 1;   // 0 means "nothing there"
}

void remove_endpoint_if_ours(const std::string& endpoint, uint64_t stamp) {
    if (endpoint.empty() || stamp == 0) return;
    const uint64_t now = endpoint_stamp(endpoint);
    if (now == 0) return;                      // already gone
    if (now == stamp) {
        ::unlink(endpoint.c_str());
        return;
    }
    LOG_INFO("leaving {} alone: something else is listening there now", endpoint);
}

bool peer_is_self(plat::Handle conn) {
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) return false;
    return cred.uid == ::getuid();
}

// --- Listener ---------------------------------------------------------------

std::expected<std::unique_ptr<Listener>, std::string> Listener::create(
    const std::string& endpoint) {
    auto self = std::unique_ptr<Listener>(new Listener());
    self->m_endpoint = endpoint;

    self->m_stop = make_signal_fd();
    if (self->m_stop < 0)
        return std::unexpected(
            std::format("cannot set up signal handling: {}", std::strerror(errno)));

    // A client that disconnects mid-reply would otherwise kill the daemon --
    // taking every running download with it -- for what is a completely
    // ordinary event.
    plat::ignore_broken_pipe();

    self->m_listen = systemd_listen_fd();
    if (self->m_listen < 0) {
        auto r = listen_at(endpoint);
        if (!r.ok()) return std::unexpected(r.error);
        self->m_listen = r.handle;
        self->m_owns_endpoint = true;
        // Immediately, while nothing else can have replaced it.
        self->m_stamp = endpoint_stamp(endpoint);
    }
    return self;
}

Listener::~Listener() {
    // Remove *before* closing, and the order is load-bearing: deciding whether
    // the path still holds our socket means fstat-ing the bound descriptor, and
    // a closed one answers nothing. Closing first turns the check into a
    // silent no-op that leaves a stale socket behind on every clean exit.
    //
    // Only an endpoint this process created is a candidate at all -- when
    // systemd owns it, the path must outlive the daemon or socket activation
    // stops working. See the header for the rest.
    if (m_owns_endpoint) remove_endpoint_if_ours(m_endpoint, m_stamp);
    plat::close_handle(m_listen);
    plat::close_handle(m_stop);
}

Listener::Event Listener::wait(std::chrono::milliseconds timeout) {
    pollfd fds[2] = {
        {.fd = m_listen, .events = POLLIN, .revents = 0},
        {.fd = m_stop,   .events = POLLIN, .revents = 0},
    };

    const int ms = timeout.count() < 0 ? -1 : (int)timeout.count();
    if (::poll(fds, 2, ms) < 0) {
        // EINTR is not a failure; the caller loops and waits again. Reporting
        // Error here would end the daemon on any signal that is not blocked.
        if (errno == EINTR) return Event::Timeout;
        LOG_ERROR("poll(): {}", std::strerror(errno));
        return Event::Error;
    }

    // Stop first: a shutdown request and a pending connection can arrive in the
    // same wait, and accepting a client the daemon is about to drop is worse
    // than making that client reconnect.
    if (fds[1].revents & POLLIN) {
        signalfd_siginfo si{};
        if (::read(m_stop, &si, sizeof(si)) == sizeof(si))
            LOG_INFO("caught signal {}, shutting down", si.ssi_signo);
        return Event::Stop;
    }
    if (fds[0].revents & POLLIN) return Event::Client;
    return Event::Timeout;
}

SocketResult Listener::accept() {
    SocketResult r;
    const int client = ::accept4(m_listen, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) {
        if (errno == EINTR || errno == EAGAIN) return r;   // ordinary; carry on
        LOG_WARN("accept(): {}", std::strerror(errno));
        return r;
    }

    // The directory is 0700, so this should be unreachable -- which is exactly
    // why it is checked. Anything that can talk to this socket can ask the
    // daemon to write a file of its choosing to disk.
    if (!peer_is_self(client)) {
        LOG_WARN("refusing a connection from another user");
        ::close(client);
        return r;
    }

    r.handle = client;
    return r;
}

}  // namespace siphon::ipc
