// siphon-host -- the Chrome native messaging host.
//
// Chrome spawns this process for a chrome.runtime.connectNative() port and
// talks to it over stdin/stdout. All it does is carry frames between that pipe
// and siphond's control endpoint, in both directions, until one side closes.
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
#include "host/relay.h"
#include "core/log.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <string_view>


namespace P = siphon::proto;
using namespace siphon;

namespace {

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
    P::write_frame(plat::stdout_handle(), body, P::kMaxFrameToBrowser);
}

}  // namespace

int main(int argc, char** argv) {
    // Chrome delivers no useful signal handling environment; a browser that
    // closed the port first must not look like a crash.
    plat::ignore_broken_pipe();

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

    return host::relay(sock.handle);
}

