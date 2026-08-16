// siphond -- the download engine daemon.
//
// It owns the downloads and a unix socket; the browser bridge, the CLI and any
// later GUI are clients of it. That split is the whole point: a download keeps
// running with every client closed, and no client ever has to tell the user to
// "launch the app first" before it can do anything.

#include "core/ipc.h"
#include "core/log.h"
#include "daemon/manager.h"
#include "daemon/session.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <csignal>
#include <cstring>
#include <string>
#include <thread>

#include <cerrno>
#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace P = siphon::proto;
using namespace siphon;

namespace {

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

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--version" || arg == "-V") {
            std::printf("siphond %s (build %d, protocol %s, %u features)\n",
                        kVersionName, kBuild, P::version_string().c_str(),
                        P::kFeatureCount);
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::printf(
                "usage: siphond [--version]\n"
                "\n"
                "Runs the siphon download engine and listens on\n"
                "  %s\n"
                "Normally started on demand by systemd socket activation; running it\n"
                "by hand is for watching the log ($SIPHON_LOG=debug).\n",
                P::socket_path().c_str());
            return 0;
        }
        std::fprintf(stderr, "siphond: unknown argument '%s' (try --help)\n", argv[i]);
        return 2;
    }

    // A client that disconnects mid-reply would otherwise deliver SIGPIPE and
    // kill the daemon -- taking every running download with it -- for what is a
    // completely ordinary event. write() reports EPIPE instead.
    std::signal(SIGPIPE, SIG_IGN);

    const int sigfd = make_signal_fd();
    if (sigfd < 0) {
        LOG_ERROR("cannot set up signal handling: {}", std::strerror(errno));
        return 1;
    }

    const std::string path = P::socket_path();

    // Prefer the socket systemd already bound. Doing our own bind in that case
    // would create a second socket at the same path and orphan every client
    // queued on the first.
    int listen_fd = ipc::systemd_listen_fd();
    bool own_socket = false;
    if (listen_fd < 0) {
        auto r = ipc::listen_at(path);
        if (!r.ok()) {
            LOG_ERROR("{}", r.error);
            return 1;
        }
        listen_fd = r.fd;
        own_socket = true;
    }

    LOG_INFO("siphond {} (build {}, protocol {}) listening on {}",
             kVersionName, kBuild, P::version_string(), path);
    // Construct the manager before the first client can reach it, so no
    // accept() races the singleton into existence.
    (void)daemon::Manager::instance();

    const unsigned self_uid = (unsigned)::getuid();

    pollfd fds[2] = {
        {.fd = listen_fd, .events = POLLIN, .revents = 0},
        {.fd = sigfd,     .events = POLLIN, .revents = 0},
    };

    // A socket-activated daemon has no reason to sit resident with nothing to
    // do -- systemd will start it again the moment a client connects, and the
    // socket stays bound in the meantime so nothing is refused. Run by hand it
    // never exits on its own: somebody is watching the log, and having it
    // vanish out from under them would be the wrong kind of clever.
    const bool may_idle_exit = !own_socket;
    constexpr int kPollMs = 5000;
    constexpr int kIdleTicksBeforeExit = 60;   // 5 minutes of nothing at all
    int idle_ticks = 0;

    bool running = true;
    while (running) {
        if (::poll(fds, 2, may_idle_exit ? kPollMs : -1) < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("poll(): {}", std::strerror(errno));
            break;
        }

        // Idle means no downloads, nothing queued, and nobody subscribed. A
        // single byte still moving keeps it alive, which is the only rule that
        // matters here.
        if (may_idle_exit) {
            if (daemon::Manager::instance().idle()) {
                if (++idle_ticks >= kIdleTicksBeforeExit) {
                    LOG_INFO("nothing to do for {} minutes; exiting (systemd will start "
                             "us again on the next connection)",
                             (kPollMs / 1000) * kIdleTicksBeforeExit / 60);
                    break;
                }
            } else {
                idle_ticks = 0;
            }
        }

        if (fds[1].revents & POLLIN) {
            signalfd_siginfo si{};
            if (::read(sigfd, &si, sizeof(si)) == sizeof(si))
                LOG_INFO("caught signal {}, shutting down", si.ssi_signo);
            running = false;
            break;
        }

        if (!(fds[0].revents & POLLIN)) continue;
        idle_ticks = 0;

        int client = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            LOG_WARN("accept(): {}", std::strerror(errno));
            continue;
        }

        // The directory is 0700, so this should be unreachable -- which is
        // exactly why it is checked. Anything that can talk to this socket can
        // ask the daemon to write a file of its choosing to disk.
        const unsigned uid = ipc::peer_uid(client);
        if (uid != self_uid) {
            LOG_WARN("refusing connection from uid {} (siphond runs as {})", uid, self_uid);
            ::close(client);
            continue;
        }

        // Thread per client. This is a control socket carrying a handful of
        // small messages per second from at most a few clients; the bytes that
        // actually matter never come through here. An event loop would be
        // machinery bought for no traffic.
        std::thread(daemon::serve_client, client).detach();
    }

    // Stop the downloads before the socket: a task that is still writing when
    // the process exits loses the bytes since its last control-file save, and
    // shutdown() pauses rather than cancels so they are picked up next time.
    daemon::Manager::instance().shutdown();

    ::close(sigfd);
    ::close(listen_fd);
    // Only unlink a socket this process created. When systemd owns it, the
    // path must outlive the daemon or socket activation stops working.
    if (own_socket) ::unlink(path.c_str());

    LOG_INFO("siphond stopped");
    return 0;
}
