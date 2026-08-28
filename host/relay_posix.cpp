// The Linux relay loop: poll() on the daemon socket and stdin.

#include "host/relay.h"

#include "core/log.h"
#include "proto/siphon_proto.h"

#include <cerrno>
#include <cstring>
#include <string>

#include <poll.h>

namespace P = siphon::proto;

namespace siphon::host {

int relay(plat::Handle daemon) {
    const plat::Handle in = plat::stdin_handle();
    const plat::Handle out = plat::stdout_handle();

    // Once Chrome closes stdin there may still be a reply in flight from the
    // daemon, and exiting the moment EOF is seen throws it away. That is not a
    // hypothetical: chrome.runtime.sendNativeMessage writes one message and
    // closes the pipe immediately, so the *entire* answer is always in flight
    // at EOF. So stdin closing stops the read side only, and the relay keeps
    // draining the daemon until it closes too or goes quiet.
    bool chrome_open = true;

    std::string frame;
    for (;;) {
        pollfd fds[2] = {
            {.fd = daemon, .events = POLLIN, .revents = 0},
            {.fd = in,     .events = POLLIN, .revents = 0},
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
            const auto rr = P::read_frame(daemon, frame);
            if (rr == P::FrameResult::Closed) {
                LOG_DEBUG("siphond closed the connection");
                break;
            }
            if (rr != P::FrameResult::Ok) {
                LOG_WARN("bad frame from siphond; exiting");
                break;
            }
            const auto wr = P::write_frame(out, frame, P::kMaxFrameToBrowser);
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
            const auto rr = P::read_frame(in, frame, P::kMaxFrameFromBrowser);
            if (rr == P::FrameResult::Closed) {
                LOG_DEBUG("Chrome closed the port; draining siphond");
                chrome_open = false;
                continue;
            }
            if (rr != P::FrameResult::Ok) {
                LOG_WARN("bad frame from Chrome; exiting");
                break;
            }
            if (P::write_frame(daemon, frame) != P::FrameResult::Ok) {
                LOG_WARN("siphond went away mid-write");
                break;
            }
        }
    }

    plat::close_handle(daemon);
    return 0;
}

}  // namespace siphon::host
