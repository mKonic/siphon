#include "core/store/sidecar.h"

#include "core/log.h"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>

#include <fcntl.h>
#include <unistd.h>

using nlohmann::json;

namespace siphon::store {

std::filesystem::path Sidecar::path_for(const std::filesystem::path& output) {
    return output.string() + ".siphon";
}

std::expected<void, std::string> Sidecar::save(const std::filesystem::path& output) const {
    const auto target = path_for(output);
    const auto tmp = std::filesystem::path(target.string() + ".tmp");

    json j;
    j["format"] = kFormat;
    j["url"] = url;
    j["final_url"] = final_url;
    j["total"] = total;
    j["etag"] = etag;
    j["last_modified"] = last_modified;

    json segs = json::array();
    for (const auto& s : segments)
        segs.push_back({{"id", s.id}, {"start", s.start}, {"cursor", s.cursor},
                        {"end", s.end}});
    j["segments"] = std::move(segs);

    const std::string body = j.dump();

    // Write, fsync, then rename. Without the fsync the rename can land before
    // the contents do, and a power cut leaves an empty sidecar next to a file
    // that is mostly downloaded -- the exact case this is here to survive.
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return std::unexpected(std::format("cannot write {}: {}", tmp.string(),
                                           std::strerror(errno)));
    size_t written = 0;
    while (written < body.size()) {
        const ssize_t n = ::write(fd, body.data() + written, body.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const std::string err = std::format("cannot write {}: {}", tmp.string(),
                                                std::strerror(errno));
            ::close(fd);
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return std::unexpected(err);
        }
        written += (size_t)n;
    }
    ::fdatasync(fd);
    ::close(fd);

    std::error_code ec;
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return std::unexpected(std::format("cannot replace {}: {}", target.string(),
                                           ec.message()));
    }
    return {};
}

std::expected<Sidecar, std::string> Sidecar::load(const std::filesystem::path& output) {
    const auto target = path_for(output);
    std::ifstream in(target, std::ios::binary);
    if (!in) return std::unexpected(std::format("no control file at {}", target.string()));

    json j;
    try {
        in >> j;
    } catch (const json::exception& e) {
        return std::unexpected(std::format("{} is not readable: {}", target.string(),
                                           e.what()));
    }

    if (j.value("format", 0) != kFormat)
        return std::unexpected(std::format("{} is format {}, this build writes {}",
                                           target.string(), j.value("format", 0), kFormat));

    Sidecar s;
    s.url = j.value("url", std::string());
    s.final_url = j.value("final_url", std::string());
    s.total = j.value("total", (int64_t)-1);
    s.etag = j.value("etag", std::string());
    s.last_modified = j.value("last_modified", std::string());

    if (!j.contains("segments") || !j["segments"].is_array())
        return std::unexpected(std::format("{} has no segment list", target.string()));
    for (const auto& e : j["segments"]) {
        segment::SegmentState st;
        st.id = e.value("id", 0);
        st.start = e.value("start", (int64_t)0);
        st.cursor = e.value("cursor", (int64_t)0);
        st.end = e.value("end", (int64_t)0);
        s.segments.push_back(st);
    }
    if (s.segments.empty())
        return std::unexpected(std::format("{} has an empty segment list", target.string()));
    return s;
}

std::string Sidecar::mismatch_against(int64_t now_total, const std::string& now_etag,
                                      const std::string& now_last_modified) const {
    // Length first: it is the one every server sends and the one whose change
    // is unambiguous.
    if (total >= 0 && now_total >= 0 && total != now_total)
        return std::format("the file is {} bytes now but was {} when the download "
                           "started", now_total, total);

    // An ETag is the strongest signal available, so a change in it is decisive
    // even when the length happens to match.
    if (!etag.empty() && !now_etag.empty() && etag != now_etag)
        return "the file changed on the server (its ETag is different)";

    // Last-Modified only gets a say when there is no ETag on either side --
    // plenty of servers regenerate it without the bytes changing, and treating
    // that as a mismatch would throw away good downloads.
    if (etag.empty() && now_etag.empty() && !last_modified.empty() &&
        !now_last_modified.empty() && last_modified != now_last_modified)
        return "the file changed on the server (its Last-Modified is different)";

    // Nothing to check against is not the same as a match. Resuming against a
    // server that offers no validators at all is a gamble, and the honest
    // answer is to say so and start over.
    if (etag.empty() && now_etag.empty() && last_modified.empty() &&
        now_last_modified.empty() && total < 0)
        return "the server offers no way to tell whether the file changed";

    return {};
}

void Sidecar::remove(const std::filesystem::path& output) {
    std::error_code ec;
    std::filesystem::remove(path_for(output), ec);
    if (ec) LOG_WARN("could not remove {}: {}", path_for(output).string(), ec.message());
}

}  // namespace siphon::store
