#include "core/task/download.h"

#include "core/categories.h"
#include "core/hash/sha256.h"
#include "core/http/headers.h"
#include "core/log.h"
#include "core/metalink.h"
#include "core/store/sidecar.h"
#include "core/task/rate_meter.h"
#include "core/task/tuner.h"

#include <algorithm>
#include <cstring>
#include <format>

#include <curl/curl.h>

namespace siphon::task {

const char* to_string(TaskKind kind) {
    switch (kind) {
        case TaskKind::Http:  return "http";
        case TaskKind::Media: return "media";
        case TaskKind::Push:  return "push";
    }
    return "http";
}

TaskKind task_kind_from_name(std::string_view name) {
    if (name == "media") return TaskKind::Media;
    if (name == "push") return TaskKind::Push;
    return TaskKind::Http;
}

namespace {

// libcurl's global init is not thread-safe and must happen once. Doing it from
// a function-local static means no caller has to remember to, and no test has
// to sequence it.
void ensure_curl_init() {
    static const bool done = [] {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return true;
    }();
    (void)done;
}

// text/html, whatever charset it dragged along with it.
bool is_html(std::string_view content_type) {
    const auto semicolon = content_type.find(';');
    if (semicolon != std::string_view::npos) content_type = content_type.substr(0, semicolon);
    while (!content_type.empty() && content_type.back() == ' ') content_type.remove_suffix(1);

    std::string lowered(content_type);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return lowered == "text/html" || lowered == "application/xhtml+xml";
}

// Somebody downloading `index.html` on purpose is not making the mistake this is
// looking for, and telling them so would be worse than useless.
bool ends_in_html(std::string_view filename) {
    return filename.ends_with(".html") || filename.ends_with(".htm") ||
           filename.ends_with(".HTML") || filename.ends_with(".HTM");
}

size_t collect_headers(char* p, size_t sz, size_t n, void* ud) {
    static_cast<std::string*>(ud)->append(p, sz * n);
    return sz * n;
}

// Aborts the transfer once a couple of bytes have arrived. Used by probe(): a
// server that ignores Range answers 200 with the whole file, and downloading a
// 4 GB file to find that out would be a poor way to ask a question.
size_t probe_write(char* p, size_t sz, size_t n, void* ud) {
    auto* got = static_cast<size_t*>(ud);
    *got += sz * n;
    return *got >= 2 ? 0 : sz * n;   // 0 => CURLE_WRITE_ERROR, deliberately
}

}  // namespace

// Per-connection state. One easy handle bound to one segment.
struct Download::Conn {
    CURL* easy = nullptr;
    curl_slist* headers = nullptr;
    segment::Segment* seg = nullptr;
    Download* self = nullptr;
    std::string response_headers;
    char error[CURL_ERROR_SIZE] = {0};
    bool stopped_deliberately = false;   // we returned short to end the segment
    bool checked_status = false;
    // Which mirror this connection is fetching from, so a failure can be
    // charged to the right one and a success can clear its record.
    Mirror* mirror = nullptr;
    int64_t bytes_here = 0;
};

std::filesystem::path unique_path(const std::filesystem::path& desired) {
    if (!std::filesystem::exists(desired)) return desired;

    const auto dir = desired.parent_path();
    const auto stem = desired.stem().string();
    const auto ext = desired.extension().string();
    for (int i = 1; i < 100000; ++i) {
        auto candidate = dir / std::format("{} ({}){}", stem, i, ext);
        if (!std::filesystem::exists(candidate)) return candidate;
    }
    // 100000 collisions is not a naming problem any more, it is a bug
    // somewhere else; fail loudly rather than overwrite something.
    return dir / std::format("{}.{}{}", stem, std::chrono::steady_clock::now()
                                                  .time_since_epoch()
                                                  .count(), ext);
}

Download::Download(DownloadSpec spec) : m_spec(std::move(spec)) {
    m_max_rate.store(m_spec.max_rate, std::memory_order_relaxed);
    ensure_curl_init();
}

Download::~Download() {
    for (auto& c : m_conns) {
        if (m_multi && c->easy) curl_multi_remove_handle((CURLM*)m_multi, c->easy);
        if (c->easy) curl_easy_cleanup(c->easy);
        if (c->headers) curl_slist_free_all(c->headers);
    }
    m_conns.clear();
    if (m_multi) curl_multi_cleanup((CURLM*)m_multi);
}

void Download::resume_from(const std::vector<segment::SegmentState>& state) {
    m_resume_state = state;
}

std::expected<ProbeResult, std::string> Download::probe() {
    CURL* c = curl_easy_init();
    if (!c) return std::unexpected("curl_easy_init failed");

    std::string headers;
    size_t got = 0;
    char error[CURL_ERROR_SIZE] = {0};

    curl_easy_setopt(c, CURLOPT_URL, m_spec.url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 20L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, collect_headers);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, probe_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &got);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    // Identity, always. A compressed range response makes byte offsets stop
    // meaning file offsets, and the corruption surfaces nowhere near here.
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "identity");
    curl_easy_setopt(c, CURLOPT_RANGE, "0-0");

    curl_slist* list = nullptr;
    for (const auto& h : m_spec.context.headers) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    if (!m_spec.context.cookie_file.empty())
        curl_easy_setopt(c, CURLOPT_COOKIEFILE, m_spec.context.cookie_file.c_str());

    const CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    const char* effective = nullptr;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &effective);

    ProbeResult out;
    out.final_url = effective ? effective : m_spec.url;

    // CURLE_WRITE_ERROR is how probe_write stops a 200; it is success here.
    if (rc != CURLE_OK && rc != CURLE_WRITE_ERROR) {
        const std::string err = error[0] ? error : curl_easy_strerror(rc);
        if (list) curl_slist_free_all(list);
        curl_easy_cleanup(c);
        return std::unexpected(err);
    }

    if (status >= 400) {
        if (list) curl_slist_free_all(list);
        curl_easy_cleanup(c);
        return std::unexpected(std::format("server answered {}", status));
    }

    if (status == 206) {
        // The only evidence that ranges work. Content-Range also carries the
        // real total, which is more trustworthy than Content-Length on a
        // partial response (that one describes the *part*).
        int64_t first = 0, last = 0, total = -1;
        const auto cr = http::header_value(headers, "Content-Range");
        if (cr && http::parse_content_range(*cr, first, last, total) && first == 0) {
            out.ranges = total > 0;
            out.total = total;
        } else {
            LOG_WARN("206 with an unusable Content-Range ({}); treating the server as "
                     "range-less", cr.value_or("absent"));
        }
    } else {
        // 200 to a ranged request. Either the server has no range support or it
        // advertises it and ignores it -- the liar. Both mean one connection.
        if (const auto ar = http::header_value(headers, "Accept-Ranges");
            ar && *ar != "none")
            LOG_WARN("{} advertises Accept-Ranges but answered 200 to a ranged request; "
                     "using a single connection", out.final_url);
        curl_off_t len = 0;
        if (curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &len) == CURLE_OK &&
            len > 0)
            out.total = (int64_t)len;
    }

    if (const auto ct = http::header_value(headers, "Content-Type")) out.content_type = *ct;
    if (const auto et = http::header_value(headers, "ETag")) out.etag = *et;
    if (const auto lm = http::header_value(headers, "Last-Modified")) out.last_modified = *lm;

    // Filename, most authoritative source first.
    std::string name;
    if (!m_spec.filename.empty()) {
        name = m_spec.filename;
    } else if (const auto cd = http::header_value(headers, "Content-Disposition")) {
        if (const auto fn = http::filename_from_content_disposition(*cd)) name = *fn;
    }
    // Whether the server named a file itself, which is the difference between
    // "here is a download" and "here is a page". Recorded before the URL
    // fallback fills `name` in, because the fallback always succeeds and would
    // erase the distinction.
    const bool server_named_it = !name.empty();
    if (name.empty())
        if (const auto fn = http::filename_from_url(out.final_url)) name = *fn;
    out.filename = http::safe_filename(name);
    out.looks_like_a_page = !server_named_it && is_html(out.content_type) &&
                            !ends_in_html(out.filename);

    // Free mirrors, from a server that publishes them: RFC 6249 Link headers
    // point at other copies of this exact response, and RFC 3230's Digest says
    // what it should hash to. Both arrive on the probe that had to happen
    // anyway, so this costs nothing on servers that do not send them.
    for (const auto& m : mirrors_from_link_headers(headers)) out.mirrors.push_back(m.url);
    out.sha256 = sha256_from_digest_header(headers);
    out.is_metalink = looks_like_metalink(out.content_type, out.filename);

    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(c);

    m_probe = out;
    m_probed = true;
    return out;
}

std::expected<std::string, std::string> Download::fetch_document(const std::string& url,
                                                                 size_t limit) {
    CURL* c = curl_easy_init();
    if (!c) return std::unexpected("curl_easy_init failed");

    struct Sink {
        std::string body;
        size_t limit;
    } sink{{}, limit};

    const auto write = [](char* data, size_t size, size_t nmemb, void* userdata) -> size_t {
        auto* s = static_cast<Sink*>(userdata);
        const size_t len = size * nmemb;
        if (s->body.size() + len > s->limit) return 0;   // aborts the transfer
        s->body.append(data, len);
        return len;
    };

    char error[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 20L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, (curl_write_callback)write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "identity");

    curl_slist* list = nullptr;
    for (const auto& h : m_spec.context.headers) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    if (!m_spec.context.cookie_file.empty())
        curl_easy_setopt(c, CURLOPT_COOKIEFILE, m_spec.context.cookie_file.c_str());

    const CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(c);

    if (rc == CURLE_WRITE_ERROR)
        return std::unexpected(std::format("that document is larger than {} bytes; it "
                                           "is not a Metalink", limit));
    if (rc != CURLE_OK)
        return std::unexpected(error[0] ? error : curl_easy_strerror(rc));
    if (status >= 400) return std::unexpected(std::format("server answered {}", status));
    return sink.body;
}

std::expected<void, std::string> Download::follow_metalink() {
    m_followed_metalink = true;
    const auto source = m_probe.final_url.empty() ? m_spec.url : m_probe.final_url;

    // A megabyte is far more than any real Metalink; the largest published ones
    // listing hundreds of mirrors are a few tens of kilobytes.
    const auto document = fetch_document(source, 1u << 20);
    if (!document) return std::unexpected(std::format("cannot read the Metalink at {}: {}",
                                                      source, document.error()));

    MetalinkFile file;
    std::string error;
    if (!parse_metalink(*document, file, error))
        return std::unexpected(std::format("{}: {}", source, error));

    LOG_INFO("Metalink at {} lists {} source{} for {}", source, file.urls.size(),
             file.urls.size() == 1 ? "" : "s",
             file.name.empty() ? "the file" : file.name);

    // The first URL becomes the one that gets probed; the rest are mirrors. The
    // published name and digest are taken only where the caller said nothing --
    // an explicit --name or --sha256 is an instruction, not a suggestion.
    m_spec.url = file.urls.front().url;
    m_spec.mirrors.clear();
    for (size_t i = 1; i < file.urls.size(); ++i)
        m_spec.mirrors.push_back(file.urls[i].url);
    if (m_spec.filename.empty() && !file.name.empty())
        m_spec.filename = http::safe_filename(file.name);
    if (m_spec.expected_sha256.empty()) m_spec.expected_sha256 = file.sha256;

    // Everything learned from the Metalink document itself is about the
    // document, not about the file. Probe again.
    m_probed = false;
    m_probe = ProbeResult{};
    auto again = probe();
    if (!again) return std::unexpected(again.error());
    // A Metalink that says how big the file is, against a server that says
    // something else, means one of them is describing a different file -- and
    // the segment map is about to be built on one of those numbers.
    if (file.size > 0 && m_probe.total > 0 && file.size != m_probe.total)
        return std::unexpected(std::format(
            "the Metalink says {} is {} bytes but {} serves {}; they are not the "
            "same file", file.name.empty() ? "that file" : file.name, file.size,
            m_spec.url, m_probe.total));
    return {};
}

std::expected<void, std::string> Download::prepare() {
    if (!m_probed) {
        auto p = probe();
        if (!p) return std::unexpected(p.error());
    }

    // A .metalink is a real file and someone may simply want it, so following
    // one is asked for rather than assumed.
    if (m_spec.follow_metalink && m_probe.is_metalink && !m_followed_metalink)
        if (auto followed = follow_metalink(); !followed)
            return std::unexpected(followed.error());

    // Refuse a page rather than save it. Somebody who pasted a video URL into a
    // download manager is not asking for 200 KB of HTML named after the last
    // path component, and the fix is one flag away -- so the message is the
    // flag. An explicit filename or a Content-Disposition means the server or
    // the user did mean it, and those never reach here.
    if (m_probe.looks_like_a_page)
        return std::unexpected(std::format(
            "{} returned a web page, not a file. If it is a page *about* a "
            "download, use the direct link; if it is a media page, add it with "
            "kind \"media\" (`siphon add --media`) to hand it to yt-dlp",
            m_probe.final_url.empty() ? m_spec.url : m_probe.final_url));

    // --- where else this file can come from ---------------------------------
    //
    // The probed URL first, because it is the one whose size and validators the
    // whole segment map is built on. Everything after it is an alternative that
    // has to serve the same bytes; a mirror that does not is caught by the
    // digest, and if there is no digest it is caught by nothing, which is
    // exactly why a Metalink carries one.
    //
    // Ranges are required. Without them a mirror can only ever serve the whole
    // file from zero, which would overwrite other segments' bytes at the wrong
    // offsets -- so a range-less download uses one source however many are
    // listed.
    if (m_probe.ranges) {
        std::vector<std::string> all;
        all.push_back(m_probe.final_url.empty() ? m_spec.url : m_probe.final_url);
        for (const auto& u : m_spec.mirrors) all.push_back(u);
        for (const auto& u : m_probe.mirrors) all.push_back(u);

        for (const auto& u : all) {
            if (u.empty()) continue;
            const bool already = std::any_of(
                m_mirrors.begin(), m_mirrors.end(),
                [&u](const Mirror& m) { return m.url == u; });
            if (!already) m_mirrors.push_back(Mirror{u, 0, 0, true});
        }
        // One source is not a mirror set; leaving the list empty keeps every
        // connection on the plain single-URL path and the bookkeeping out of the
        // ordinary case.
        if (m_mirrors.size() < 2) {
            m_mirrors.clear();
        } else {
            LOG_INFO("{} sources for {}", m_mirrors.size(), m_probe.filename);
            // Worth saying out loud. With one origin the ETag and If-Range catch
            // a file that changed underneath; across origins they cannot -- an
            // ETag is per-server -- so the digest is the only thing that would
            // notice one mirror serving a different build.
            if (m_spec.expected_sha256.empty() && m_probe.sha256.empty())
                LOG_WARN("{} sources and no published digest: nothing would notice "
                         "if one of them served different bytes", m_mirrors.size());
        }
    }

    // A digest the caller supplied wins over one the server advertised: the
    // caller's came from a Metalink or from a person who typed it, and the
    // server's came from the same place the bytes will.
    if (m_spec.expected_sha256.empty() && !m_probe.sha256.empty())
        m_spec.expected_sha256 = m_probe.sha256;

    // The category folder is decided here rather than by the caller because here
    // is the first moment the real filename is known: it comes from
    // Content-Disposition as often as from the URL, and routing on a guess made
    // before the request would file half the downloads under the wrong heading.
    std::filesystem::path directory = m_spec.save_dir;
    if (m_spec.sort_by_type && !directory.empty()) {
        const auto folder = m_spec.rules.category_dir(m_spec.rules.category_of(m_probe.filename));
        if (!folder.empty()) {
            directory /= folder;
            std::error_code ec;
            std::filesystem::create_directories(directory, ec);
            if (ec) {
                // Not fatal. A download that lands in the base directory is a
                // download; one that fails because a folder could not be made is
                // a bug report.
                LOG_WARN("cannot create {}: {} -- saving to {} instead",
                         directory.string(), ec.message(), m_spec.save_dir.string());
                directory = m_spec.save_dir;
            }
        }
    }

    const auto base = directory.empty()
                          ? std::filesystem::path(m_probe.filename)
                          : directory / m_probe.filename;
    m_output_path = base;

    // Resume is automatic: the presence of a control file beside the target is
    // what says "this file is incomplete". Asking the user to opt in would mean
    // the common case -- re-adding a URL after a laptop lid closed -- silently
    // starts over.
    bool resuming = !m_resume_state.empty();
    if (!resuming) {
        if (auto saved = store::Sidecar::load(base)) {
            const auto why = saved->mismatch_against(m_probe.total, m_probe.etag,
                                                     m_probe.last_modified);
            if (why.empty() && std::filesystem::exists(base)) {
                m_resume_state = saved->segments;
                resuming = true;
                LOG_INFO("resuming {} from a previous run", base.string());
            } else {
                // Starting over is the safe answer, but the partial file must
                // go with the stale control file -- leaving it would let a
                // later run resume against bytes from a different revision.
                LOG_INFO("not resuming {}: {}", base.string(),
                         why.empty() ? "the partial file is gone" : why);
                store::Sidecar::remove(base);
                std::error_code ec;
                std::filesystem::remove(base, ec);
            }
        }
    }
    if (!resuming) m_output_path = unique_path(m_output_path);
    m_resuming = resuming;

    if (auto r = m_file.open(m_output_path, m_probe.total, resuming); !r)
        return std::unexpected(r.error());

    if (resuming) {
        std::string error;
        m_map = segment::SegmentMap::restore(m_probe.total, m_resume_state, error);
        if (!m_map)
            return std::unexpected(std::format("cannot resume: {}", error));
        m_downloaded.store(m_map->downloaded(), std::memory_order_relaxed);
    } else {
        m_map = std::make_unique<segment::SegmentMap>(m_probe.total);
    }
    return {};
}

void Download::configure(void* handle, const Conn& conn) const {
    CURL* easy = (CURL*)handle;
    // The mirror this connection was given, or the probed URL when there is only
    // one place to get the file from.
    const char* url = conn.mirror ? conn.mirror->url.c_str()
                                  : (m_probe.final_url.empty() ? m_spec.url.c_str()
                                                               : m_probe.final_url.c_str());
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 20L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 30L);
    // Never let a wedged connection hold the whole download open forever: under
    // 1 KiB/s for 60 seconds is dead, and dynamic segmentation means its work
    // gets picked up by someone else anyway.
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "identity");
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Download::write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, (void*)&conn);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, collect_headers);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, (void*)&conn.response_headers);
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, (void*)conn.error);
    curl_easy_setopt(easy, CURLOPT_PRIVATE, (void*)&conn);
    if (conn.headers) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, conn.headers);
    if (!m_spec.context.cookie_file.empty())
        curl_easy_setopt(easy, CURLOPT_COOKIEFILE, m_spec.context.cookie_file.c_str());
}

segment::Segment* Download::orphaned_segment() const {
    if (!m_map) return nullptr;
    for (auto* seg : const_cast<segment::SegmentMap&>(*m_map).incomplete()) {
        const bool busy = std::any_of(
            m_conns.begin(), m_conns.end(),
            [seg](const std::unique_ptr<Conn>& c) { return c->seg == seg; });
        if (busy) continue;
        const bool waiting = std::any_of(
            m_pending.begin(), m_pending.end(),
            [seg](const Retry& r) { return r.seg == seg; });
        if (!waiting) return seg;
    }
    return nullptr;
}

Download::Mirror* Download::choose_mirror() {
    // Spread across mirrors first, then prefer the ones listed earlier -- which
    // is priority order, because that is how the metalink sorted them. Least
    // loaded rather than round-robin so that a mirror whose connections keep
    // dying does not keep being handed new ones while a working one sits idle.
    Mirror* best = nullptr;
    for (auto& m : m_mirrors) {
        if (!m.usable) continue;
        if (!best || m.in_flight < best->in_flight) best = &m;
    }
    return best;
}

bool Download::add_connection(segment::Segment* seg) {
    if (!seg) return false;

    auto conn = std::make_unique<Conn>();
    conn->seg = seg;
    conn->self = this;
    if (!m_mirrors.empty()) {
        conn->mirror = choose_mirror();
        // Every mirror written off. The caller sees no connection rather than
        // one pointed at a host that has stopped answering.
        if (!conn->mirror) return false;
        ++conn->mirror->in_flight;
    }
    conn->easy = curl_easy_init();
    if (!conn->easy) return false;

    for (const auto& h : m_spec.context.headers)
        conn->headers = curl_slist_append(conn->headers, h.c_str());

    configure(conn->easy, *conn);

    // Resume from wherever this segment actually is, not from its start -- on a
    // resumed download the cursor is already well past it.
    if (m_probe.ranges) {
        const auto bounds = m_map->snapshot();
        int64_t from = seg->start, to = seg->start;
        for (const auto& s : bounds)
            if (s.id == seg->id) { from = s.cursor; to = s.end - 1; }
        const std::string range = std::format("{}-{}", from, to);
        curl_easy_setopt(conn->easy, CURLOPT_RANGE, range.c_str());
        // If-Range makes the server itself refuse a resume against a file that
        // changed, instead of handing back bytes from a different version.
        //
        // Never to a mirror, though. The ETag came from the primary, and a
        // different host serving the identical file will still have its own --
        // ETags are per-origin and usually derived from an inode. Sending it
        // would make every mirror answer 200 with the whole body, which this
        // engine correctly treats as fatal corruption. So the validator guards
        // the origin it came from, and what guards the mirrors is the digest.
        const bool is_primary = !conn->mirror || conn->mirror == &m_mirrors.front();
        if (!m_probe.etag.empty() && is_primary) {
            conn->headers = curl_slist_append(
                conn->headers, std::format("If-Range: {}", m_probe.etag).c_str());
            curl_easy_setopt(conn->easy, CURLOPT_HTTPHEADER, conn->headers);
        }
        LOG_DEBUG("segment {}: requesting bytes {}", seg->id, range);
    }

    curl_multi_add_handle((CURLM*)m_multi, conn->easy);
    m_conns.push_back(std::move(conn));
    apply_rate_limit();
    return true;
}

void Download::set_max_rate(int64_t bytes_per_sec) {
    m_max_rate.store(std::max<int64_t>(0, bytes_per_sec), std::memory_order_relaxed);
    // The handles are owned by the transfer thread, so a caller on another
    // thread only records the number; the run loop applies it on its next turn.
}

void Download::apply_rate_limit() {
    const int64_t limit = m_max_rate.load(std::memory_order_relaxed);
    const size_t conns = m_conns.size();
    if (limit == m_applied_rate && conns == m_applied_conns) return;
    m_applied_rate = limit;
    m_applied_conns = conns;
    if (limit <= 0 || m_conns.empty()) {
        // Going from limited to unlimited has to actively clear the option --
        // libcurl keeps the last value otherwise.
        for (auto& c : m_conns)
            curl_easy_setopt(c->easy, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)0);
        return;
    }
    // Divide, do not replicate: a limit applied per connection would let a task
    // with eight connections use eight times what was asked for, which is the
    // opposite of what someone setting a limit wants. At least 1 B/s per
    // connection, because 0 means unlimited to libcurl and that would turn a
    // very low limit into no limit at all.
    const curl_off_t share =
        std::max<curl_off_t>(1, (curl_off_t)(limit / (int64_t)m_conns.size()));
    for (auto& c : m_conns)
        curl_easy_setopt(c->easy, CURLOPT_MAX_RECV_SPEED_LARGE, share);
}

size_t Download::write_cb(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* conn = static_cast<Conn*>(userdata);
    Download* self = conn->self;
    const size_t len = size * nmemb;
    if (len == 0) return 0;

    // The first body byte is the last moment to notice that the server ignored
    // the Range it was sent. Writing a full-file response into a segment's
    // offsets is exactly the silent corruption this check exists to prevent.
    if (!conn->checked_status) {
        conn->checked_status = true;
        long status = 0;
        curl_easy_getinfo(conn->easy, CURLINFO_RESPONSE_CODE, &status);
        if (self->m_probe.ranges && status == 200) {
            self->m_failure =
                "server ignored Range mid-download and sent the whole file";
            return 0;
        }
        if (status >= 400) {
            self->m_failure = std::format("server answered {}", status);
            return 0;
        }
        // An unexpected Content-Encoding would mean these bytes are not the
        // file's bytes. identity was requested; a server that compresses anyway
        // must not have its output written at file offsets.
        if (const auto ce = http::header_value(conn->response_headers, "Content-Encoding");
            ce && *ce != "identity" && !ce->empty()) {
            self->m_failure =
                std::format("server sent Content-Encoding: {} despite identity being "
                            "requested; byte offsets would be meaningless", *ce);
            return 0;
        }
    }

    // Claim first, write second. Reading the cursor and end separately and then
    // writing against them is the race that hands the same bytes to two
    // connections when a steal lands in between -- see the note at the top of
    // segment_map.h. The claim is indivisible with respect to a steal; the
    // write, which is the slow part, happens outside the map's lock.
    const segment::Claim claim = self->m_map->claim(conn->seg, (int64_t)len);
    if (claim.empty()) {
        conn->stopped_deliberately = true;
        return 0;   // this segment was stolen out from under us; stop cleanly
    }

    if (auto r = self->m_file.write_at(claim.offset, data, (size_t)claim.length); !r) {
        // Give the range back, or the sidecar records bytes as present that
        // were never written and a later resume skips over a hole.
        self->m_map->unclaim(conn->seg, claim);
        self->m_failure = r.error();
        return 0;
    }

    const int64_t allowed = claim.length;
    self->m_downloaded.fetch_add(allowed, std::memory_order_relaxed);
    conn->bytes_here += allowed;
    // Bytes are the only evidence a mirror is working. Clearing the count here
    // rather than at the end of a transfer means a mirror that delivers most of
    // a segment and then dies is not written off for it.
    if (conn->mirror) conn->mirror->failures = 0;

    if ((size_t)allowed < len) {
        // Wrote up to the segment boundary and no further. Returning short
        // aborts this transfer, which is the intended end of the segment.
        conn->stopped_deliberately = true;
        return (size_t)allowed;
    }
    return len;
}

bool is_retryable_curl_error(int curl_code) {
    switch ((CURLcode)curl_code) {
        // The network, not the download. Every one of these can succeed on the
        // next attempt against an unchanged URL.
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_PARTIAL_FILE:
        case CURLE_HTTP2:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_GOT_NOTHING:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_AGAIN:
        case CURLE_HTTP2_STREAM:
        case CURLE_RECURSIVE_API_CALL:
            return true;
        default:
            // Everything else -- a bad URL, a certificate that will not verify,
            // an unsupported protocol, a refused login -- would fail exactly the
            // same way on every attempt. Retrying those is just a slower way to
            // report the same error.
            return false;
    }
}

bool Download::schedule_retry(segment::Segment* seg, const std::string& why) {
    m_last_transport_error = why;

    // Any ground gained since the last dead connection means the retries are
    // working; the budget starts over. Without this a long download over a
    // flaky link would spend its allowance early and then die hours later at
    // 90% with a budget that had never been refilled.
    const int64_t now_bytes = m_downloaded.load(std::memory_order_relaxed);
    if (now_bytes > m_bytes_at_retry) m_futile = 0;
    m_bytes_at_retry = now_bytes;

    ++m_futile;
    ++m_retries_total;
    if (m_futile > m_spec.max_futile_retries) return false;

    // 1, 2, 4, 8... seconds, levelling off at half a minute. Long enough that a
    // host having a bad time is left alone, short enough that a blip costs a
    // second.
    const auto delay = std::chrono::seconds(
        std::min<int64_t>(30, (int64_t)1 << std::min(m_futile - 1, 5)));
    m_pending.push_back({seg, std::chrono::steady_clock::now() + delay});
    LOG_WARN("segment {} died ({}); attempt {} of {} in {}s", seg->id, why, m_futile,
             m_spec.max_futile_retries, delay.count());
    return true;
}

void Download::start_due_retries(std::chrono::steady_clock::time_point now) {
    std::erase_if(m_pending, [&](const Retry& r) {
        if (r.due > now) return false;
        // The wait may have made it moot: another connection can finish a
        // segment that was waiting to be retried.
        if (m_map->remaining_of(r.seg) > 0) add_connection(r.seg);
        return true;
    });
}

void Download::remove_connection(Conn* conn) {
    if (conn->mirror && conn->mirror->in_flight > 0) --conn->mirror->in_flight;
    curl_multi_remove_handle((CURLM*)m_multi, conn->easy);
    curl_easy_cleanup(conn->easy);
    if (conn->headers) curl_slist_free_all(conn->headers);
    conn->easy = nullptr;
    conn->headers = nullptr;
    std::erase_if(m_conns, [conn](const std::unique_ptr<Conn>& c) { return c.get() == conn; });
    apply_rate_limit();   // the survivors inherit the departed one's share
}

Outcome Download::run(std::string& error) {
    if (!m_map || !m_file.is_open()) {
        error = "prepare() was not called";
        return Outcome::Failed;
    }

    m_multi = curl_multi_init();
    if (!m_multi) {
        error = "curl_multi_init failed";
        return Outcome::Failed;
    }
    // One TCP connection per segment to the same host is the point, so the
    // per-host cap has to be at least the connection count. Left at curl's
    // default it silently serialises segments and the download looks
    // mysteriously single-threaded.
    curl_multi_setopt((CURLM*)m_multi, CURLMOPT_MAX_HOST_CONNECTIONS,
                      (long)std::max(1, m_spec.connections));
    curl_multi_setopt((CURLM*)m_multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);

    // connections <= 0 means "decide for me". Start from whatever this host
    // taught a previous download, or from a small number and ramp -- never from
    // a constant somebody picked.
    int target = m_spec.connections;
    if (target <= 0) {
        const int learned = host_limits::recall(
            host_of(m_probe.final_url.empty() ? m_spec.url : m_probe.final_url));
        target = learned > 0 ? learned : 2;
        if (learned > 0) LOG_DEBUG("starting at {} connections, learned from a previous "
                                   "download from this host", learned);
    }
    const int start_target = std::max(1, target);

    // Start one connection per segment that still has work, then split to fill
    // out the requested connection count.
    for (auto* seg : m_map->incomplete()) {
        if ((int)m_conns.size() >= start_target) break;
        add_connection(seg);
    }
    while (m_probe.ranges && (int)m_conns.size() < start_target) {
        auto* seg = m_map->steal(m_spec.min_split);
        if (!seg) break;
        add_connection(seg);
    }
    if (m_conns.empty()) {
        error = m_map->complete() ? "" : "no connections could be started";
        curl_multi_cleanup((CURLM*)m_multi);
        m_multi = nullptr;
        return m_map->complete() ? Outcome::Completed : Outcome::Failed;
    }

    auto last_tick = std::chrono::steady_clock::now();
    auto last_save = last_tick;
    int64_t last_bytes = m_downloaded.load(std::memory_order_relaxed);
    RateMeter meter;
    meter.start(last_bytes, last_tick);
    Outcome outcome = Outcome::Failed;

    // Only worth keeping state for a download that could actually be resumed.
    // Without ranges a restart begins at zero anyway, and a control file would
    // just be a promise that cannot be kept.
    const bool resumable = m_probe.ranges && m_probe.total > 0;

    // The connection count is measured, not chosen -- see tuner.h. Ramping only
    // makes sense where segments can be split at all.
    ConnectionTuner tuner(std::max(1, m_spec.connections));
    const bool may_ramp = m_probe.ranges && m_spec.connections <= 0;
    if (!may_ramp) tuner.cannot_split();
    auto last_ramp = last_tick;
    // The tuner is judged on the average over its own interval, not on the
    // half-second sample the UI shows. A spot reading of a TCP flow varies by
    // more than the threshold on its own, so comparing two of them decides the
    // connection count by coin toss -- which is exactly what it used to do.
    int64_t bytes_at_last_ramp = last_bytes;

    for (;;) {
        int running = 0;
        const CURLMcode mc = curl_multi_perform((CURLM*)m_multi, &running);
        if (mc != CURLM_OK) {
            error = curl_multi_strerror(mc);
            break;
        }

        // Drain completions before deciding whether to keep going: a handle
        // that just finished can hand its slot to a stolen segment, and the
        // loop should not exit while there is still work to steal.
        int queued = 0;
        while (CURLMsg* msg = curl_multi_info_read((CURLM*)m_multi, &queued)) {
            if (msg->msg != CURLMSG_DONE) continue;

            Conn* conn = nullptr;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, (char**)&conn);
            if (!conn) continue;

            const CURLcode rc = msg->data.result;
            const bool ok = rc == CURLE_OK ||
                            (rc == CURLE_WRITE_ERROR && conn->stopped_deliberately);

            // 429 and 503 are the server asking for fewer connections. That is
            // an instruction rather than a measurement, so it stops the ramp
            // outright -- continuing to probe a host that is already refusing
            // is how a download turns into a ban.
            long status = 0;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &status);
            if (status == 429 || status == 503) {
                tuner.throttled((int)m_conns.size());
                m_throttled = true;
            }

            // A connection that died having received nothing, while others are
            // moving bytes, is not a broken link -- it is the server refusing
            // this much concurrency without saying so. ash-speed.hetzner.com
            // does exactly this: it accepts the TCP connection and then sends
            // nothing until the 30s timeout, and only answers 429 once you push
            // further. Retrying that connection reproduces it; the only thing
            // that helps is asking for fewer.
            if (!ok && conn->bytes_here == 0 && m_conns.size() > 1 &&
                m_downloaded.load(std::memory_order_relaxed) > 0) {
                if (++m_starved >= 2) {
                    m_starved = 0;
                    tuner.throttled((int)m_conns.size());
                    LOG_INFO("connections are being starved rather than refused; "
                             "asking for fewer");
                }
            }

            const bool pushback = status == 429 || status == 503;

            // A dead connection is not a dead download. Ranges plus dynamic
            // segmentation mean the bytes this one did not get are simply
            // fetched again -- surviving exactly this is why a download manager
            // exists at all, and failing an 8 GB transfer because one segment
            // timed out once is the bug that behaviour prevents. Only a fault
            // that would repeat identically forever is fatal here; the rest wait
            // out a backoff and try again.
            bool wait_and_retry = false;
            if (!ok && m_failure.empty() && !pushback) {
                const std::string why = conn->error[0] ? conn->error
                                                       : curl_easy_strerror(rc);
                if (is_retryable_curl_error(rc) && m_spec.max_futile_retries > 0)
                    wait_and_retry = true;
                else {
                    m_failure = why;
                    LOG_WARN("segment {} failed: {}", conn->seg->id, m_failure);
                }
            }
            // 429 and 503 arrive as a *successful* transfer carrying a refusal,
            // so they never reach the branch above. Reconnecting immediately is
            // the one response guaranteed to be wrong: the server just asked for
            // less. Back off on the same clock as a broken connection.
            if (pushback) wait_and_retry = true;

            segment::Segment* finished = conn->seg;
            const std::string why = conn->error[0] ? conn->error
                                                   : (pushback
                                                          ? std::format("server answered {}", status)
                                                          : curl_easy_strerror(rc));
            // Charge the trouble to the mirror that caused it. A connection that
            // delivered nothing and died is evidence about that host; one that
            // delivered bytes first is not, and write_cb has already cleared it.
            if (conn->mirror && (wait_and_retry || !ok) && conn->bytes_here == 0) {
                Mirror& m = *conn->mirror;
                const int still_usable = (int)std::count_if(
                    m_mirrors.begin(), m_mirrors.end(),
                    [](const Mirror& x) { return x.usable; });
                // Three strikes and it is out for the rest of this download.
                // Not permanently: the next download re-reads the mirror list,
                // and a host that was down an hour ago may not be now.
                //
                // Never the last one, though. Dropping it would leave nothing to
                // connect with and turn a slow download into an immediate
                // failure -- and if every source really is dead, the futility
                // budget says so with a much better message.
                if (++m.failures >= 3 && still_usable > 1) {
                    m.usable = false;
                    LOG_WARN("dropping mirror {}: {}", m.url, why);
                }
            }
            remove_connection(conn);

            if (!m_failure.empty()) break;

            if (wait_and_retry && m_map->remaining_of(finished) > 0) {
                if (!schedule_retry(finished, why)) {
                    m_failure = std::format(
                        "gave up after {} attempts that gained nothing; last error: {}",
                        m_futile, m_last_transport_error);
                    break;
                }
                continue;
            }

            // The segment may still have bytes left if the connection died
            // short of its end; put a connection back on it. Otherwise steal --
            // and if there is nothing left worth splitting, pick up anything
            // that was stranded rather than letting this connection go.
            segment::Segment* next = finished;
            if (m_map->remaining_of(finished) == 0) {
                next = m_probe.ranges ? m_map->steal(m_spec.min_split) : nullptr;
                if (!next) next = orphaned_segment();
            }
            if (next) add_connection(next);
        }

        if (!m_failure.empty()) {
            error = m_failure;
            outcome = Outcome::Failed;
            break;
        }
        if (m_cancel.load(std::memory_order_relaxed)) {
            outcome = Outcome::Cancelled;
            break;
        }
        if (m_pause.load(std::memory_order_relaxed)) {
            outcome = Outcome::Paused;
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        start_due_retries(now);

        // Pending retries count as work in flight. Without that, a task whose
        // last connection just died would be declared finished-with-holes in the
        // same turn it decided to try again.
        if (m_conns.empty() && m_pending.empty()) {
            const bool done = m_map->total() < 0 ? true : m_map->complete();
            if (done) {
                outcome = Outcome::Completed;
            } else if (segment::Segment* stranded = orphaned_segment();
                       stranded && add_connection(stranded)) {
                // Not finished, and something was left behind. Going round again
                // is always right here: the alternative is reporting a failure
                // for bytes nobody ever asked for, which is what this used to do
                // at 99% of an eight-gigabyte download.
                continue;
            } else {
                error = "connections ended with bytes still missing";
                outcome = Outcome::Failed;
            }
            break;
        }

        // 100 ms so pause and cancel are noticed promptly even when the network
        // is silent; curl_multi_poll returns early whenever there is activity.
        // With no handles left it simply sleeps out the timeout, which is what
        // waiting on a backoff should cost.
        int numfds = 0;
        curl_multi_poll((CURLM*)m_multi, nullptr, 0, 100, &numfds);

        // Every few seconds, not every write: an fsync per chunk would make the
        // download disk-bound, and the cost of a crash is at most the bytes
        // since the last save, which get fetched again.
        if (resumable && std::chrono::duration<double>(now - last_save).count() >= 3.0) {
            save_state();
            last_save = now;
        }

        // Smoothed rather than the raw half-second sample -- see rate_meter.h.
        if (meter.sample(m_downloaded.load(std::memory_order_relaxed), now))
            m_rate.store(meter.rate(), std::memory_order_relaxed);

        // Judge the ramp on a slower clock than the rate: a connection needs a
        // couple of seconds of real transfer before its contribution means
        // anything.
        apply_rate_limit();

        // The *reduction* half runs even when the connection count was pinned by
        // the caller. A 429 is the server's instruction and it outranks a number
        // a user typed: obeying it is the difference between a download that
        // slows down and one that fails outright, which is what happened with
        // `--connections 8` against a host that caps concurrency.
        if (!may_ramp && m_conns.size() > 1) {
            const int target = std::max(1, tuner.desired());
            while (tuner.ceiling() > 0 && (int)m_conns.size() > target)
                remove_connection(m_conns.back().get());
        }

        if (may_ramp) {
            const double ramp_secs = std::chrono::duration<double>(now - last_ramp).count();
            if (ramp_secs >= 2.0) {
                last_ramp = now;
                const int64_t bytes = m_downloaded.load(std::memory_order_relaxed);
                const double window_rate = (double)(bytes - bytes_at_last_ramp) / ramp_secs;
                bytes_at_last_ramp = bytes;

                const int before = (int)m_conns.size();
                const auto action = tuner.tick(window_rate, before);

                // Move toward what the tuner wants rather than by one, because
                // the probe doubles: an overshoot from 8 to 16 has to fall back
                // to 8, and stepping down one connection every two seconds
                // would spend half a minute doing it.
                const int target = std::max(1, tuner.desired());
                if (action == ConnectionTuner::Action::Add) {
                    for (int i = before; i < target; ++i) {
                        segment::Segment* seg = m_map->steal(m_spec.min_split);
                        if (!seg) {
                            // The file, not a policy, said stop -- but only if
                            // nothing could be split at all. Getting fewer
                            // connections than asked for is an ordinary result
                            // near the end of a download.
                            if (i == before) tuner.cannot_split();
                            break;
                        }
                        add_connection(seg);
                    }
                } else if (action == ConnectionTuner::Action::Remove) {
                    // Drop the newest first: they are the ones that did not pay
                    // for themselves, and they have the least invested in them.
                    while ((int)m_conns.size() > std::max(1, target))
                        remove_connection(m_conns.back().get());
                }
            }
        }
    }

    meter.stop();
    m_rate.store(meter.rate(), std::memory_order_relaxed);

    // Tear down every remaining handle before the multi goes away.
    while (!m_conns.empty()) remove_connection(m_conns.back().get());
    curl_multi_cleanup((CURLM*)m_multi);
    m_multi = nullptr;

    if (may_ramp && tuner.ceiling() > 0) {
        host_limits::remember(host_of(m_probe.final_url.empty() ? m_spec.url
                                                                : m_probe.final_url),
                              tuner.ceiling());
        LOG_INFO("settled on {} connections: {}", tuner.ceiling(), tuner.summary());
    }

    m_file.sync();

    // A paused or failed download is the case the control file exists for, so
    // it is written last thing rather than left at whatever the last periodic
    // save happened to catch.
    if (resumable && outcome != Outcome::Completed && outcome != Outcome::Cancelled)
        save_state();
    if (outcome == Outcome::Cancelled) {
        // Cancelling means the user does not want the file. Leaving a partial
        // one and its control file behind would make the next attempt silently
        // resume something that was deliberately abandoned.
        store::Sidecar::remove(m_output_path);
        m_file.close();
        std::error_code ec;
        std::filesystem::remove(m_output_path, ec);
    }
    if (outcome == Outcome::Completed) {
        // Before the control file is removed, because a file that fails its
        // digest has not finished -- it has produced the wrong bytes, and the
        // partial state is the only thing that could explain how.
        if (const auto bad = verify_digest(); !bad.empty()) {
            error = bad;
            m_file.close();
            // Deleted, not kept. A file with a published hash that does not
            // match is either corrupt or not the file that was asked for, and
            // leaving it means the next thing to touch it treats it as genuine.
            std::error_code ec;
            std::filesystem::remove(m_output_path, ec);
            store::Sidecar::remove(m_output_path);
            return Outcome::Failed;
        }
        if (const auto bad = m_map->check_invariants(); !bad.empty()) {
            // Reaching here means the segment bookkeeping disagrees with itself
            // and the file on disk cannot be trusted. Better a loud failure
            // than a plausible-looking corrupt file.
            error = std::format("internal: segment map is inconsistent after a complete "
                                "download ({})", bad);
            return Outcome::Failed;
        }
        m_file.close();
        // The control file is the "incomplete" flag; removing it is what marks
        // the download done.
        store::Sidecar::remove(m_output_path);
    }
    return outcome;
}

std::string Download::verify_digest() {
    if (m_spec.expected_sha256.empty()) return {};

    // The file has to be on the device before it is read back, or this hashes
    // the page cache and proves nothing about what was written.
    m_file.sync();
    const auto got = hash::sha256_file(m_output_path);
    if (!got) {
        // Not being able to check is not the same as failing the check, and
        // deleting a good file because the disk hiccuped would be worse than
        // saying so.
        LOG_WARN("cannot verify {}: {}", m_output_path.string(), got.error());
        return {};
    }
    if (hash::digest_matches(m_spec.expected_sha256, *got)) {
        LOG_INFO("{} matches its published SHA-256", m_output_path.filename().string());
        return {};
    }
    return std::format(
        "the finished file does not match its published SHA-256 (expected {}, got "
        "{}). It was downloaded from {} source{} and has been deleted.",
        m_spec.expected_sha256, *got, std::max<size_t>(1, m_mirrors.size()),
        m_mirrors.size() == 1 ? "" : "s");
}

void Download::save_state() {
    if (!m_map) return;
    store::Sidecar s;
    s.url = m_spec.url;
    s.final_url = m_probe.final_url;
    s.total = m_probe.total;
    s.etag = m_probe.etag;
    s.last_modified = m_probe.last_modified;
    s.segments = m_map->snapshot();

    // The file has to be on the device before the control file claims it is,
    // or a crash between the two leaves the sidecar promising bytes that were
    // still in the page cache.
    m_file.sync();
    if (auto r = s.save(m_output_path); !r)
        LOG_WARN("could not save resume state: {}", r.error());
}

Progress Download::progress() const {
    Progress p;
    p.downloaded = m_downloaded.load(std::memory_order_relaxed);
    p.total = m_probe.total;
    p.bytes_per_sec = m_rate.load(std::memory_order_relaxed);
    p.connections = (int)m_conns.size();
    p.segments = m_map ? (int)m_map->segment_count() : 0;
    p.retries = m_retries_total;
    return p;
}

}  // namespace siphon::task
