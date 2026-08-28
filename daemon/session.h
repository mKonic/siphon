#pragma once
// One connected client. The browser bridge, the CLI and a later GUI are all
// just this -- the daemon does not know or care which it is talking to beyond
// what the client says in `ping`, and it must not: a capability that only one
// kind of client gets is a capability that has to be reimplemented the first
// time a second client wants it.

#include "core/platform/platform.h"
#include "proto/siphon_version.h"

#include <nlohmann/json.hpp>
#include <string>

namespace siphon::daemon {

// Answer one request. Pure with respect to the socket -- it takes parsed JSON
// and returns JSON, which is what makes the whole request surface testable
// without opening a socket at all.
//
// `subscribe` is the one verb this cannot answer: it needs the socket the
// pushes will go to, so serve_client() handles it and dispatch() rejects it.
nlohmann::json dispatch(const nlohmann::json& request);

// Read frames from `conn` until the peer closes, answering each. Runs on its
// own thread; returns when the client disconnects, and closes `conn` on the way
// out.
void serve_client(plat::Handle conn);

// Build the "your two halves disagree" message, or an empty string when they
// agree. Names the artifact to update rather than quoting numbers: a user can
// act on "rebuild siphond", not on "protocol 100 != 110".
// `daemon_build` defaults to this build's own number; it is a parameter so the
// "both numbers are known" branch is reachable from a test even when the build
// itself is 0 for want of a git tree.
std::string version_complaint(int client_build, int client_protocol,
                              const std::string& client_kind,
                              int daemon_build = kBuild);

}  // namespace siphon::daemon
