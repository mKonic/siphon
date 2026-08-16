#include "core/ipc.h"
#include "core/log.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>

#include <fcntl.h>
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

}  // namespace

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

SocketResult listen_at(const std::string& path) {
    SocketResult r;

    const auto dir = std::filesystem::path(path).parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        r.error = std::format("cannot create {}: {}", dir.string(), ec.message());
        return r;
    }
    // 0700: the socket's real protection is that nothing else can enter the
    // directory. The mode on the socket itself is secondary and is not honoured
    // on every kernel/filesystem combination.
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);

    if (std::filesystem::exists(path)) {
        if (someone_listening(path)) {
            r.error = std::format("another siphond is already listening on {}", path);
            return r;
        }
        LOG_WARN("removing stale socket {} (nothing listening)", path);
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

    r.fd = fd;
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
            r.fd = fd;
            return r;
        }
        const int saved = errno;
        ::close(fd);

        // One retry, and only after asking systemd to start the daemon. If the
        // socket unit is enabled this branch is never reached -- the kernel
        // queues the connection and systemd starts siphond underneath it.
        if (!start_daemon || attempt == 1) {
            r.error = std::format(
                "cannot reach siphond at {}: {}{}", path, std::strerror(saved),
                saved == ENOENT || saved == ECONNREFUSED
                    ? " (is it installed? try: systemctl --user start siphond)"
                    : "");
            return r;
        }
        LOG_DEBUG("no daemon at {}, asking systemd to start it", path);
        if (std::system("systemctl --user start siphond.service 2>/dev/null") != 0) {
            // Not fatal on its own -- systemd may not be managing this daemon
            // at all. Fall through to the second connect attempt and let that
            // produce the error the user sees.
            LOG_DEBUG("systemctl start failed or unavailable");
        }
    }
    return r;
}

unsigned peer_uid(int fd) {
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0)
        return (unsigned)-1;
    return (unsigned)cred.uid;
}

}  // namespace siphon::ipc
