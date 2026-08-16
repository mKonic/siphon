// siphon-host -- the Chrome native messaging host.
//
// Chrome spawns this process for a chrome.runtime.connectNative() port and
// talks to it over stdin/stdout. All it does is carry frames between that pipe
// and siphond's unix socket, in both directions, until one side closes.
//
// It links neither the engine nor curl on purpose. The predecessor to this
// project made the native host a *mode* of the GUI binary, detected by
// fstat-ing stdin to see whether it was a FIFO, and that guess decides whether
// a window opens. A separate binary that can only relay cannot get that wrong,
// and it is small enough to read in one sitting.
//
// The one piece of policy here: the relay must be concurrent, not
// request/response. siphond pushes progress frames unprompted, and a host that
// only wrote to stdout after reading from stdin would hold them until the
// extension happened to ask something.

#include "core/ipc.h"
#include "core/log.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <string_view>

#include <poll.h>
#include <unistd.h>

namespace P = siphon::proto;
using namespace siphon;

namespace {

constexpr int kStdin = 0;
constexpr int kStdout = 1;

// The only JSON this binary ever composes is the one error below, so it escapes
// a string by hand rather than pulling in a parser. Everything else it handles
// is opaque bytes it never looks inside -- which is the property that keeps the
// relay from needing to be updated every time the protocol grows a field.
std::string json_quote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if ((unsigned char)c < 0x20)
                    out += std::format("\\u{:04x}", (unsigned char)c);
                else
                    out += c;
        }
    }
    return out + "\"";
}

// Tell the extension why nothing is going to happen, in the one shape it can
// always parse. Without this the port just closes and chrome.runtime.lastError
// says "Native host has exited", which is true and useless.
void report_unreachable(const std::string& why) {
    const std::string body =
        std::string("{\"type\":\"error\",\"connected\":false,\"error\":") +
        json_quote(why) + ",\"build\":" + std::to_string(kBuild) + "}";
    P::write_frame(kStdout, body, P::kMaxFrameToBrowser);
}

}  // namespace

int main(int argc, char** argv) {
    // Chrome delivers no useful signal handling environment; a SIGPIPE from a
    // browser that closed the port first must not look like a crash.
    std::signal(SIGPIPE, SIG_IGN);

    if (argc >= 2 && std::strcmp(argv[1], "--version") == 0) {
        std::printf("siphon-host %s (build %d, protocol %s)\n",
                    kVersionName, kBuild, P::version_string().c_str());
        return 0;
    }

    // Chrome passes the calling extension's origin as argv[1]. The manifest's
    // allowed_origins is what actually enforces who may connect -- Chrome
    // refuses to launch this binary for anyone else -- so this is logged, not
    // checked. Re-checking it here would imply a guarantee this process cannot
    // make.
    if (argc >= 2) LOG_DEBUG("launched for origin {}", argv[1]);

    const std::string path = P::socket_path();
    auto sock = ipc::connect_to(path);
    if (!sock.ok()) {
        LOG_ERROR("{}", sock.error);
        report_unreachable(sock.error);
        return 1;
    }
    LOG_DEBUG("relaying between Chrome and {}", path);

    // Once Chrome closes stdin there may still be a reply in flight from the
    // daemon, and exiting the moment EOF is seen throws it away. That is not a
    // hypothetical: chrome.runtime.sendNativeMessage writes one message and
    // closes the pipe immediately, so the *entire* answer is always in flight
    // at EOF. So stdin closing stops the read side only, and the relay keeps
    // draining the daemon until it closes too or goes quiet.
    bool chrome_open = true;
    constexpr int kDrainMs = 2000;

    std::string frame;
    for (;;) {
        pollfd fds[2] = {
            {.fd = sock.fd, .events = POLLIN, .revents = 0},
            {.fd = kStdin,  .events = POLLIN, .revents = 0},
        };
        const nfds_t nfds = chrome_open ? 2 : 1;

        const int rc = ::poll(fds, nfds, chrome_open ? -1 : kDrainMs);
        if (rc < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("poll(): {}", std::strerror(errno));
            break;
        }
        if (rc == 0) {  // only reachable while draining
            LOG_DEBUG("nothing further from siphond after Chrome closed; exiting");
            break;
        }

        // daemon -> Chrome, handled first so a pending reply is delivered
        // before an EOF on the other side can end the loop.
        //
        // The 1 MiB ceiling is Chrome's and is not negotiable, so an oversized
        // frame is dropped with a complaint rather than written -- writing it
        // would desynchronise the stream and take down the port for every later
        // message too.
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            const auto rr = P::read_frame(sock.fd, frame);
            if (rr == P::FrameResult::Closed) {
                LOG_DEBUG("siphond closed the connection");
                break;
            }
            if (rr != P::FrameResult::Ok) {
                LOG_WARN("bad frame from siphond; exiting");
                break;
            }
            const auto wr = P::write_frame(kStdout, frame, P::kMaxFrameToBrowser);
            if (wr == P::FrameResult::TooLarge) {
                LOG_ERROR("siphond sent {} bytes, over Chrome's 1 MiB frame limit; dropped",
                          frame.size());
            } else if (wr != P::FrameResult::Ok) {
                LOG_DEBUG("Chrome closed stdout");
                break;
            }
            continue;  // drain everything queued before looking at stdin again
        }

        // Chrome -> daemon. Chrome allows a frame up to 64 MiB in this
        // direction; the daemon applies its own limit, so the relay just
        // carries whatever arrives.
        if (chrome_open && (fds[1].revents & (POLLIN | POLLHUP))) {
            const auto rr = P::read_frame(kStdin, frame, P::kMaxFrameFromBrowser);
            if (rr == P::FrameResult::Closed) {
                LOG_DEBUG("Chrome closed the port; draining siphond");
                chrome_open = false;
                continue;
            }
            if (rr != P::FrameResult::Ok) {
                LOG_WARN("bad frame from Chrome; exiting");
                break;
            }
            if (P::write_frame(sock.fd, frame) != P::FrameResult::Ok) {
                LOG_WARN("siphond went away mid-write");
                break;
            }
        }
    }

    ::close(sock.fd);
    return 0;
}
