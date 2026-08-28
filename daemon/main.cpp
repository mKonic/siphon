// siphond -- the download engine daemon.
//
// It owns the downloads and the control endpoint; the browser bridge, the CLI
// and the desktop app are clients of it. That split is the whole point: a
// download keeps running with every client closed, and no client ever has to
// tell the user to "launch the app first".
//
// There is no operating system in this file. Binding the endpoint, waiting on
// "a client connected or it is time to stop", and deciding whether a caller is
// allowed to talk to us are all behind ipc::Listener, which has one
// implementation per platform. What is left here is policy: when to exit, what
// order to shut down in, and what to say.

#include "core/ipc.h"
#include "core/log.h"
#include "daemon/manager.h"
#include "daemon/session.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <chrono>
#include <string>
#include <thread>

namespace P = siphon::proto;
using namespace siphon;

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

    const std::string endpoint = P::socket_path();

    auto listener = ipc::Listener::create(endpoint);
    if (!listener) {
        LOG_ERROR("{}", listener.error());
        return 1;
    }

    LOG_INFO("siphond {} (build {}, protocol {}) listening on {}",
             kVersionName, kBuild, P::version_string(), endpoint);
    // Construct the manager before the first client can reach it, so no accept
    // races the singleton into existence.
    (void)daemon::Manager::instance();

    // A socket-activated daemon has no reason to sit resident with nothing to
    // do -- systemd will start it again the moment a client connects, and the
    // endpoint stays bound in the meantime so nothing is refused. Run by hand,
    // or on a system with no activation at all, it never exits on its own:
    // somebody is watching the log, or nothing would bring it back.
    const bool may_idle_exit = !(*listener)->owns_endpoint();
    constexpr auto kTick = std::chrono::milliseconds(5000);
    constexpr int kIdleTicksBeforeExit = 60;   // 5 minutes of nothing at all
    int idle_ticks = 0;

    for (bool running = true; running;) {
        const auto event = (*listener)->wait(may_idle_exit ? kTick
                                                           : std::chrono::milliseconds(-1));
        if (event == ipc::Listener::Event::Stop) break;
        if (event == ipc::Listener::Event::Error) break;

        // Idle means no downloads, nothing queued, and nobody subscribed. A
        // single byte still moving keeps it alive, which is the only rule that
        // matters here.
        if (may_idle_exit) {
            if (daemon::Manager::instance().idle()) {
                if (++idle_ticks >= kIdleTicksBeforeExit) {
                    LOG_INFO("nothing to do for {} minutes; exiting (systemd will start "
                             "us again on the next connection)",
                             kTick.count() / 1000 * kIdleTicksBeforeExit / 60);
                    break;
                }
            } else {
                idle_ticks = 0;
            }
        }

        if (event != ipc::Listener::Event::Client) continue;
        idle_ticks = 0;

        auto client = (*listener)->accept();
        // An unset handle with no error is an ordinary non-event: a refused
        // peer, or an accept interrupted by a signal. Neither ends the loop.
        if (!client.ok()) {
            if (!client.error.empty()) LOG_WARN("{}", client.error);
            continue;
        }

        // Thread per client. This is a control endpoint carrying a handful of
        // small messages per second from at most a few clients; the bytes that
        // actually matter never come through here. An event loop would be
        // machinery bought for no traffic.
        std::thread(daemon::serve_client, client.handle).detach();
    }

    // Stop the downloads before the endpoint: a task that is still writing when
    // the process exits loses the bytes since its last control-file save, and
    // shutdown() pauses rather than cancels so they are picked up next time.
    daemon::Manager::instance().shutdown();
    listener->reset();   // closes, and removes the endpoint if it owns it

    LOG_INFO("siphond stopped");
    return 0;
}
