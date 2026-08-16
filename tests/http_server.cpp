#include "tests/http_server.h"

#include "core/base64.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <format>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

namespace siphon::test {
namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

// A test states a digest as hex because that is how anyone reads one; the wire
// form is base64, so the conversion happens here rather than in every test.
std::string base64_of_hex(std::string_view hex) {
    std::vector<uint8_t> raw;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        const auto value = std::string(hex.substr(i, 2));
        raw.push_back((uint8_t)std::stoul(value, nullptr, 16));
    }
    return base64_encode(raw.data(), raw.size());
}

std::string trim(std::string_view s) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string_view::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(b, e - b + 1));
}

bool write_all(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    while (len) {
        ssize_t n = ::send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

bool write_str(int fd, std::string_view s) {
    return write_all(fd, s.data(), s.size());
}

// "bytes=100-199" / "bytes=100-". Anything else is treated as absent, which is
// what a real server does with a range form it does not implement.
bool parse_range(const std::string& value, int64_t total, int64_t& first, int64_t& last) {
    if (!value.starts_with("bytes=")) return false;
    const std::string spec = value.substr(6);
    if (spec.find(',') != std::string::npos) return false;  // multipart: not implemented
    const auto dash = spec.find('-');
    if (dash == std::string::npos) return false;

    const std::string a = trim(spec.substr(0, dash));
    const std::string b = trim(spec.substr(dash + 1));
    if (a.empty()) {
        // suffix form "bytes=-500": the last 500 bytes
        if (b.empty()) return false;
        const int64_t n = std::stoll(b);
        if (n <= 0) return false;
        first = std::max<int64_t>(0, total - n);
        last = total - 1;
        return true;
    }
    first = std::stoll(a);
    last = b.empty() ? total - 1 : std::stoll(b);
    if (first < 0 || first >= total) return false;
    last = std::min(last, total - 1);
    return last >= first;
}

std::vector<uint8_t> gzip_compress(const uint8_t* data, size_t len) {
    z_stream zs{};
    // windowBits 15 + 16 selects a gzip wrapper rather than zlib's own.
    deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
    std::vector<uint8_t> out(deflateBound(&zs, (uLong)len) + 32);
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = (uInt)len;
    zs.next_out = out.data();
    zs.avail_out = (uInt)out.size();
    deflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

}  // namespace

std::vector<uint8_t> pattern_body(size_t size) {
    std::vector<uint8_t> v(size);
    // A cheap mixing function of the offset. Two different offsets almost never
    // agree, so a segment written to the wrong place shows up as a specific
    // wrong byte rather than as a hash that merely differs.
    for (size_t i = 0; i < size; ++i)
        v[i] = (uint8_t)((i * 31u + (i >> 8) * 17u + 7u) & 0xff);
    return v;
}

bool check_pattern(const std::vector<uint8_t>& data, size_t offset) {
    for (size_t i = 0; i < data.size(); ++i) {
        const size_t abs = offset + i;
        if (data[i] != (uint8_t)((abs * 31u + (abs >> 8) * 17u + 7u) & 0xff))
            return false;
    }
    return true;
}

TestServer::TestServer(Behavior behavior) : m_behavior(std::move(behavior)) {
    // A client that hangs up mid-body is the normal case here, not an error.
    std::signal(SIGPIPE, SIG_IGN);

    m_listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    ::setsockopt(m_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // let the kernel pick, so parallel runs cannot collide
    ::bind(m_listen_fd, (sockaddr*)&addr, sizeof(addr));
    ::listen(m_listen_fd, 64);

    socklen_t len = sizeof(addr);
    ::getsockname(m_listen_fd, (sockaddr*)&addr, &len);
    m_port = ntohs(addr.sin_port);

    m_thread = std::thread([this] { accept_loop(); });
}

TestServer::~TestServer() {
    m_stop = true;
    ::shutdown(m_listen_fd, SHUT_RDWR);
    ::close(m_listen_fd);
    if (m_thread.joinable()) m_thread.join();
}

std::string TestServer::url(const std::string& path) const {
    return std::format("http://127.0.0.1:{}{}", m_port, path);
}

std::vector<RecordedRequest> TestServer::requests() const {
    std::lock_guard lk(m_mutex);
    return m_requests;
}

size_t TestServer::request_count() const {
    std::lock_guard lk(m_mutex);
    return m_requests.size();
}

size_t TestServer::ranged_request_count() const {
    std::lock_guard lk(m_mutex);
    return (size_t)std::count_if(m_requests.begin(), m_requests.end(),
                                 [](const RecordedRequest& r) { return r.has("range"); });
}

void TestServer::clear_requests() {
    std::lock_guard lk(m_mutex);
    m_requests.clear();
}

void TestServer::set_behavior(Behavior behavior) {
    std::lock_guard lk(m_mutex);
    m_behavior = std::move(behavior);
}

void TestServer::accept_loop() {
    std::vector<std::thread> workers;
    while (!m_stop) {
        int fd = ::accept4(m_listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (m_stop) break;
            if (errno == EINTR) continue;
            break;
        }
        workers.emplace_back([this, fd] { serve(fd); ::close(fd); });
    }
    for (auto& w : workers) if (w.joinable()) w.join();
}

void TestServer::serve(int fd) {
    // Nagle would batch the drip in the stall case and defeat the point of it.
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    std::string buf;
    for (;;) {
        // --- read one request ------------------------------------------------
        size_t header_end;
        for (;;) {
            header_end = buf.find("\r\n\r\n");
            if (header_end != std::string::npos) break;
            char tmp[4096];
            ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) return;  // client hung up between requests: normal
            buf.append(tmp, (size_t)n);
        }

        RecordedRequest req;
        {
            const std::string head = buf.substr(0, header_end);
            buf.erase(0, header_end + 4);

            size_t line_end = head.find("\r\n");
            const std::string request_line = head.substr(0, line_end);
            const size_t sp1 = request_line.find(' ');
            const size_t sp2 = request_line.find(' ', sp1 + 1);
            req.method = request_line.substr(0, sp1);
            req.path = request_line.substr(sp1 + 1, sp2 - sp1 - 1);

            size_t pos = line_end + 2;
            while (pos < head.size()) {
                size_t eol = head.find("\r\n", pos);
                if (eol == std::string::npos) eol = head.size();
                const std::string line = head.substr(pos, eol - pos);
                const size_t colon = line.find(':');
                if (colon != std::string::npos)
                    req.headers[lower(trim(line.substr(0, colon)))] =
                        trim(line.substr(colon + 1));
                pos = eol + 2;
            }
        }

        Behavior b;
        int served_before;
        {
            std::lock_guard lk(m_mutex);
            m_requests.push_back(req);
            b = m_behavior;
            served_before = m_served++;
        }

        const int64_t total = (int64_t)b.body.size();
        const bool head_only = req.method == "HEAD";

        if (b.hang_up_on_request) return;   // heard, recorded, never answered

        // --- faults that answer instead of serving ----------------------------
        if (!b.redirect_to.empty() && req.path != "/redirected") {
            write_str(fd, std::format("HTTP/1.1 302 Found\r\n"
                                      "Location: {}\r\n"
                                      "Content-Length: 0\r\n\r\n", b.redirect_to));
            continue;
        }

        if (served_before < b.fail_first_n) {
            write_str(fd, std::format("HTTP/1.1 429 Too Many Requests\r\n"
                                      "Retry-After: {}\r\n"
                                      "Content-Length: 0\r\n\r\n", b.retry_after));
            continue;
        }

        if (b.require_auth && !req.has("cookie") && !req.has("authorization")) {
            write_str(fd, "HTTP/1.1 403 Forbidden\r\n"
                          "Content-Length: 0\r\n\r\n");
            continue;
        }

        // --- range handling ---------------------------------------------------
        int64_t first = 0, last = total - 1;
        bool partial = false;
        // If-Range with a validator that does not match means "send me the whole
        // thing instead" -- that is the point of it, and it is what a real server
        // does. Modelled here because a client that sends one origin's ETag to a
        // different origin gets a 200 full body where it expected a 206, and the
        // resulting corruption is exactly what this server exists to reproduce.
        const auto if_range = req.header("if-range");
        const bool validator_ok = if_range.empty() || if_range == b.etag;
        if (req.has("range") && b.honor_ranges && validator_ok)
            partial = parse_range(req.header("range"), total, first, last);
        // honor_ranges=false with advertise_accept_ranges=true is the liar: it
        // saw the Range and answers 200 with the whole body anyway.

        std::vector<uint8_t> payload(b.body.begin() + first, b.body.begin() + last + 1);
        std::string content_encoding;
        if (partial && b.gzip_ranged_responses) {
            payload = gzip_compress(payload.data(), payload.size());
            content_encoding = "gzip";
        }

        // --- headers ------------------------------------------------------------
        std::string head = partial ? "HTTP/1.1 206 Partial Content\r\n"
                                   : "HTTP/1.1 200 OK\r\n";
        head += std::format("Content-Type: {}\r\n", b.content_type);
        if (b.advertise_accept_ranges) head += "Accept-Ranges: bytes\r\n";
        if (!b.etag.empty()) head += std::format("ETag: {}\r\n", b.etag);
        if (!b.last_modified.empty())
            head += std::format("Last-Modified: {}\r\n", b.last_modified);
        if (!b.content_disposition.empty())
            head += std::format("Content-Disposition: {}\r\n", b.content_disposition);
        if (!content_encoding.empty())
            head += std::format("Content-Encoding: {}\r\n", content_encoding);
        for (size_t i = 0; i < b.link_mirrors.size(); ++i)
            head += std::format("Link: <{}>; rel=duplicate; pri={}\r\n",
                                b.link_mirrors[i], i + 1);
        if (!b.link_describedby.empty())
            head += std::format("Link: <{}>; rel=describedby; type=\"application/"
                                "metalink4+xml\"\r\n", b.link_describedby);
        if (!b.digest_sha256_hex.empty())
            head += std::format("Digest: sha-256={}\r\n",
                                base64_of_hex(b.digest_sha256_hex));
        if (partial)
            head += std::format("Content-Range: bytes {}-{}/{}\r\n", first, last, total);
        if (b.send_content_length)
            head += std::format("Content-Length: {}\r\n", payload.size());
        else
            head += "Connection: close\r\n";  // no length: EOF delimits the body
        head += "\r\n";

        if (!write_str(fd, head)) return;
        if (head_only) {
            if (!b.send_content_length) return;
            continue;
        }

        // --- body, with whatever transport fault applies ------------------------
        const bool stalling = b.stall_ms_per_chunk > 0 && first >= b.stall_from_offset;
        size_t drop_at = b.drop_after_bytes;
        // Claim one of the N allotted failures, and only when this response is
        // actually long enough to be cut short -- otherwise the one-byte probe
        // that opens every download would silently spend the budget and the
        // transfer under test would never see a fault at all.
        if (drop_at && b.drop_first_n > 0) {
            if (payload.size() <= drop_at) {
                drop_at = 0;
            } else {
                int claimed = m_dropped.load(std::memory_order_relaxed);
                while (claimed < b.drop_first_n &&
                       !m_dropped.compare_exchange_weak(claimed, claimed + 1)) {}
                if (claimed >= b.drop_first_n) drop_at = 0;   // budget spent; behave
            }
        }

        size_t sent = 0;
        while (sent < payload.size()) {
            size_t n = std::min(b.chunk_bytes, payload.size() - sent);
            if (drop_at && sent + n > drop_at) n = drop_at - sent;

            if (!write_all(fd, payload.data() + sent, n)) return;
            sent += n;

            if (drop_at && sent >= drop_at) return;  // truncate, mid-body
            if (stalling && sent < payload.size())
                std::this_thread::sleep_for(std::chrono::milliseconds(b.stall_ms_per_chunk));
        }

        if (!b.send_content_length) return;  // EOF is the delimiter
    }
}

}  // namespace siphon::test
