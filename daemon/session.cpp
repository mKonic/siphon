#include "daemon/session.h"

#include "core/base64.h"
#include "core/categories.h"
#include "core/log.h"
#include "daemon/manager.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <format>
#include <memory>
#include <mutex>
#include <vector>


using nlohmann::json;
namespace P = siphon::proto;

namespace siphon::daemon {
namespace {

json error_reply(const json& id, std::string_view message) {
    json r;
    r["id"] = id.is_null() ? json(nullptr) : id;
    r["ok"] = false;
    r["error"] = message;
    return r;
}

json ok_reply(const json& id) {
    json r;
    r["id"] = id;
    r["ok"] = true;
    return r;
}

json handle_ping(const json& req) {
    const int client_build    = req.value("build", 0);
    const int client_protocol = req.value("protocol", 0);
    const auto client_kind    = req.value("client", std::string("unknown"));

    json r;
    r["id"]       = req.value("id", json(nullptr));
    r["ok"]       = true;
    r["app"]      = "siphond";
    r["protocol"] = P::kVersion;
    r["build"]    = kBuild;
    r["name"]     = kVersionName;
    r["features"] = P::kFeatureCount;
    // Not a feature id: the protocol supports media tasks either way, and what
    // this answers is whether *this machine* has the program to run them. A
    // client greys out its media option on this rather than on a version.
    r["media"] = Manager::media_available();

    if (auto complaint = version_complaint(client_build, client_protocol, client_kind);
        !complaint.empty()) {
        r["mismatch"] = complaint;
        LOG_WARN("{}", complaint);
    }
    return r;
}

// Every verb that names a task shares this shape, and getting the "which task?"
// error wrong in six places is how a client ends up with six different messages
// for the same mistake.
json handle_task_verb(const json& req, const std::string& type) {
    const json id = req.value("id", json(nullptr));
    if (!req.contains("task") || !req["task"].is_number_integer())
        return error_reply(id, std::format("\"{}\" needs an integer \"task\"", type));

    const int task = req["task"].get<int>();
    auto& manager = Manager::instance();
    std::string error;
    bool ok = false;

    if (type == P::msg::kPause)       ok = manager.pause(task, error);
    else if (type == P::msg::kResume) ok = manager.resume(task, error);
    else if (type == P::msg::kCancel) ok = manager.cancel(task, error);
    else if (type == P::msg::kRemove) ok = manager.remove(task, error);
    else if (type == P::msg::kReveal) ok = manager.reveal(task, error);

    if (!ok) return error_reply(id, error);
    json r = ok_reply(id);
    r["task"] = task;
    return r;
}

}  // namespace

std::string version_complaint(int client_build, int client_protocol,
                              const std::string& client_kind, int daemon_build) {
    // A client that says nothing about itself is not a mismatch -- `siphon
    // ping` from a shell script is allowed to be terse. Only complain about
    // numbers a client actually claimed.
    if (client_protocol == 0 && client_build == 0) return {};

    const std::string them = client_kind == "extension" ? "the Chrome extension"
                           : client_kind == "cli"       ? "the siphon CLI"
                           : client_kind == "gui"       ? "the siphon GUI"
                                                        : "the client";

    if (client_protocol != 0 && client_protocol != P::kVersion) {
        // Build numbers, not protocol numbers, decide which side to blame --
        // protocol versions are not ordered in a way anyone can map onto an
        // installed thing.
        //
        // But 0 means "this build does not know what it is", and comparing
        // against it is exactly the mistake the sentinel exists to prevent: a
        // daemon built outside a git tree would otherwise be declared out of
        // date by every client that knew its own number. When either side is
        // unknown, say they disagree and name both remedies rather than
        // confidently pointing at the wrong one.
        const std::string base = std::format(
            "{} speaks protocol {} but siphond speaks {}",
            them, P::version_string((uint16_t)client_protocol), P::version_string());

        if (client_build == 0 || daemon_build == 0)
            return base + " -- one of them is out of date, but neither build "
                          "number is known, so update whichever you changed last "
                          "(rebuild siphond, or reload the extension)";

        return client_build < daemon_build
                   ? std::format("{} -- {} is out of date; reload the extension or "
                                 "rebuild that client", base, them)
                   : std::format("{} -- siphond is out of date; rebuild and restart "
                                 "siphond", base);
    }

    // Same protocol but different builds is normal and harmless -- that is the
    // entire reason the two axes are separate. Say it at debug level only.
    if (client_build != 0 && daemon_build != 0 && client_build != daemon_build)
        LOG_DEBUG("{} is build {}, siphond is build {} (same protocol, fine)",
                  them, client_build, daemon_build);
    return {};
}

json dispatch(const json& request) {
    if (!request.is_object())
        return error_reply(nullptr, "request must be a JSON object");

    const json id = request.value("id", json(nullptr));
    const auto type = request.value("type", std::string());
    if (type.empty()) return error_reply(id, "missing \"type\"");

    if (type == P::msg::kPing) return handle_ping(request);

    if (type == P::msg::kAdd) {
        std::string error;
        const int task = Manager::instance().add(request, error);
        if (task < 0) return error_reply(id, error);
        json r = ok_reply(id);
        r["task"] = task;
        return r;
    }

    if (type == P::msg::kList) {
        json tasks = json::array();
        for (const auto& t : Manager::instance().list()) tasks.push_back(t.to_json());
        json r = ok_reply(id);
        r["tasks"] = std::move(tasks);
        return r;
    }

    if (type == P::msg::kLimit) {
        auto& manager = Manager::instance();
        if (request.contains("bytes_per_sec")) {
            if (!request["bytes_per_sec"].is_number())
                return error_reply(id, "\"bytes_per_sec\" must be a number (0 for no limit)");
            manager.set_speed_limit((int64_t)request["bytes_per_sec"].get<double>());
        }
        if (request.contains("max_active")) {
            if (!request["max_active"].is_number_integer())
                return error_reply(id, "\"max_active\" must be an integer");
            manager.set_max_active(request["max_active"].get<int>());
        }
        json r = ok_reply(id);
        r["bytes_per_sec"] = manager.speed_limit();
        r["max_active"] = manager.max_active();
        return r;
    }

    if (type == P::msg::kPush) {
        if (!request.contains("task") || !request["task"].is_number_integer())
            return error_reply(id, "\"push\" needs an integer \"task\"");
        const int task = request["task"].get<int>();

        // Base64 rather than an array of numbers: a JSON array costs about four
        // bytes of text per byte of file and would put a 32 MiB blob over the
        // frame limit that base64 leaves room under.
        std::vector<uint8_t> bytes;
        if (request.contains("data")) {
            if (!request["data"].is_string())
                return error_reply(id, "\"data\" must be a base64 string");
            const auto encoded = request["data"].get<std::string>();
            if (!base64_decode(encoded, bytes))
                return error_reply(id, "\"data\" is not valid base64");
            if (bytes.size() > P::kMaxPushChunk)
                return error_reply(id, std::format(
                    "that chunk is {} bytes; send at most {} at a time",
                    bytes.size(), P::kMaxPushChunk));
        }

        const bool final = request.value("final", false);
        if (bytes.empty() && !final)
            return error_reply(id, "\"push\" needs \"data\", \"final\", or both");

        std::string error;
        const int64_t sent = (int64_t)bytes.size();
        if (!Manager::instance().push_bytes(task, std::move(bytes), final, error))
            return error_reply(id, error);

        // The reply is the flow control. A client that waits for it before
        // sending the next chunk cannot outrun the daemon, and nothing else in
        // this protocol would stop it filling memory with a large blob.
        json r = ok_reply(id);
        r["task"] = task;
        r["accepted"] = sent;
        return r;
    }

    if (type == P::msg::kCredentials) {
        if (!request.contains("task") || !request["task"].is_number_integer())
            return error_reply(id, "\"credentials\" needs an integer \"task\"");
        const int task = request["task"].get<int>();
        std::string error;
        if (!Manager::instance().supply_credentials(task, request, error))
            return error_reply(id, error);
        json r = ok_reply(id);
        r["task"] = task;
        // Echo back whether the task is still short of a session, so the client
        // learns immediately rather than at the next list().
        TaskSnapshot s;
        if (Manager::instance().snapshot(task, s))
            r["needs_credentials"] = s.needs_credentials;
        return r;
    }

    if (type == P::msg::kConfig) {
        auto& manager = Manager::instance();
        if (request.contains("sort_by_type")) {
            if (!request["sort_by_type"].is_boolean())
                return error_reply(id, "\"sort_by_type\" must be true or false");
            manager.set_sort_by_type(request["sort_by_type"].get<bool>());
        }
        // Validated and applied as one unit inside CategoryRules, so a request
        // naming six folders and one category that does not exist changes none
        // of the six.
        if (request.contains("folders") || request.contains("extensions")) {
            std::string error;
            if (!manager.merge_category_rules(request, error))
                return error_reply(id, error);
        }

        json r = ok_reply(id);
        r["sort_by_type"] = manager.sort_by_type();
        // Overrides only, in exactly the shape the request takes -- a client can
        // read this and send it straight back. The base table and the default
        // folder names are compiled into every client that links core, so
        // sending them would be handing a peer what it already has and would
        // make adding one extension to that table a protocol change.
        //
        // Filling the defaults in is CategoryRules::category_dir's job, which is
        // one implementation in core that the daemon and every client share, so
        // there is nothing here for the two halves to disagree about.
        r.update(manager.category_rules().to_json());
        return r;
    }

    if (type == P::msg::kClear) {
        const std::vector<int> removed = Manager::instance().clear_finished();
        json r = ok_reply(id);
        // The ids, not just a count. A client that has a row per task can drop
        // exactly those rows; one that cannot be bothered reads the size. Either
        // way it does not have to call `list` again to find out what happened.
        r["removed"] = removed;
        return r;
    }

    if (type == P::msg::kPause || type == P::msg::kResume ||
        type == P::msg::kCancel || type == P::msg::kRemove ||
        type == P::msg::kReveal)
        return handle_task_verb(request, type);

    // subscribe is answered by serve_client, which owns the socket the pushes
    // go to. Reaching here means it was routed wrong.
    if (type == P::msg::kSubscribe)
        return error_reply(id, "internal: subscribe must be handled by the session");

    return error_reply(id, std::format("unknown message type: {}", type));
}

void serve_client(plat::Handle fd) {
    // The broadcaster writes progress frames from its own thread while this one
    // is blocked reading. Two threads writing to one socket would interleave
    // halves of two frames and desynchronise the stream for good, so every
    // write to this fd goes through one mutex.
    auto write_mutex = std::make_shared<std::mutex>();
    auto alive = std::make_shared<std::atomic<bool>>(true);

    auto send = [fd, write_mutex, alive](const json& message) -> bool {
        if (!alive->load(std::memory_order_acquire)) return false;
        const std::string body = message.dump();
        std::lock_guard lk(*write_mutex);
        if (!alive->load(std::memory_order_acquire)) return false;
        const auto wr = P::write_frame(fd, body, P::kMaxFrameToBrowser);
        if (wr == P::FrameResult::TooLarge) {
            LOG_ERROR("refusing to send a {}-byte frame; Chrome's limit is 1 MiB",
                      body.size());
            return true;   // dropped, but the connection is still good
        }
        return wr == P::FrameResult::Ok;
    };

    int subscription = 0;
    std::string frame;

    for (;;) {
        const auto rr = P::read_frame(fd, frame);
        if (rr == P::FrameResult::Closed) break;
        if (rr == P::FrameResult::TooLarge) {
            LOG_WARN("client sent an oversized frame; dropping the connection");
            break;
        }
        if (rr != P::FrameResult::Ok) {
            LOG_WARN("read error on client socket; dropping the connection");
            break;
        }

        json reply;
        // A malformed frame must not take the daemon down with it. Parse
        // defensively and answer with the reason, because the peer on the other
        // end may be a browser extension whose only debugging surface is this
        // error string.
        try {
            const json request = json::parse(frame);
            const auto type = request.is_object() ? request.value("type", std::string())
                                                  : std::string();
            if (type == P::msg::kSubscribe) {
                if (subscription == 0) {
                    subscription = Manager::instance().subscribe(
                        [send](const json& message) { send(message); });
                }
                reply = ok_reply(request.value("id", json(nullptr)));
                reply["subscribed"] = true;
            } else {
                reply = dispatch(request);
            }
        } catch (const json::exception& e) {
            LOG_WARN("bad JSON from client: {}", e.what());
            reply = error_reply(nullptr, std::format("invalid JSON: {}", e.what()));
        }

        if (!send(reply)) {
            LOG_WARN("write error on client socket; dropping");
            break;
        }
    }

    // Unsubscribe *before* closing: the broadcaster may be about to write to
    // this handle, and a closed one gets reused by the next accept().
    if (subscription != 0) Manager::instance().unsubscribe(subscription);
    alive->store(false, std::memory_order_release);
    {
        std::lock_guard lk(*write_mutex);   // wait out any write in flight
        plat::close_handle(fd);
    }
}

}  // namespace siphon::daemon
