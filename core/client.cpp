#include "core/client.h"

#include "core/ipc.h"
#include "core/log.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <format>

using nlohmann::json;
namespace P = siphon::proto;

namespace siphon {

Client::~Client() { plat::close_handle(m_handle); }

bool Client::connect(const std::string& client_kind, std::string& error) {
    auto sock = ipc::connect_to(P::socket_path());
    if (!sock.ok()) {
        error = sock.error;
        return false;
    }
    m_handle = sock.handle;

    // Every client announces its own build and protocol on the first message.
    // The daemon can then say which of the two halves is behind, by name,
    // instead of leaving a user to compare numbers they have no way to map onto
    // anything they installed.
    json ping;
    ping["type"]     = P::msg::kPing;
    ping["client"]   = client_kind;
    ping["build"]    = kBuild;
    ping["protocol"] = P::kVersion;

    auto reply = request(std::move(ping), error);
    if (!reply) {
        plat::close_handle(m_handle);
        m_handle = plat::kInvalidHandle;
        return false;
    }

    m_daemon_info = *reply;
    m_mismatch = reply->value("mismatch", std::string());
    return true;
}

std::optional<json> Client::request(json req, std::string& error) {
    if (!connected()) {
        error = "not connected";
        return std::nullopt;
    }

    const int id = m_next_id++;
    req["id"] = id;

    const std::string body = req.dump();
    if (P::write_frame(m_handle, body) != P::FrameResult::Ok) {
        error = "siphond closed the connection while sending the request";
        return std::nullopt;
    }

    std::string frame;
    for (;;) {
        const auto rr = P::read_frame(m_handle, frame);
        if (rr == P::FrameResult::Closed) {
            error = "siphond closed the connection";
            return std::nullopt;
        }
        if (rr != P::FrameResult::Ok) {
            error = "bad frame from siphond";
            return std::nullopt;
        }

        json msg;
        try {
            msg = json::parse(frame);
        } catch (const json::exception& e) {
            error = std::format("siphond sent invalid JSON: {}", e.what());
            return std::nullopt;
        }

        // No id means unsolicited: a progress or state push. Deliver it and
        // keep waiting for the actual answer.
        if (!msg.contains("id") || msg["id"].is_null()) {
            if (m_on_event) m_on_event(msg);
            continue;
        }
        // A reply to some earlier request that timed out on our side should not
        // be mistaken for the answer to this one.
        if (msg["id"] != id) {
            LOG_DEBUG("ignoring stale reply id={} (waiting for {})",
                      msg["id"].dump(), id);
            continue;
        }
        return msg;
    }
}

bool Client::pump(std::string& error) {
    if (!connected()) {
        error = "not connected";
        return false;
    }
    std::string frame;
    const auto rr = P::read_frame(m_handle, frame);
    if (rr == P::FrameResult::Closed) {
        error = "siphond closed the connection";
        return false;
    }
    if (rr != P::FrameResult::Ok) {
        error = "bad frame from siphond";
        return false;
    }
    try {
        const json msg = json::parse(frame);
        if (m_on_event) m_on_event(msg);
    } catch (const json::exception& e) {
        error = std::format("siphond sent invalid JSON: {}", e.what());
        return false;
    }
    return true;
}

}  // namespace siphon
