#pragma once
// A deliberately badly-behaved HTTP server, for tests.
//
// The engine's worst failure mode is a corrupt file that only appears when one
// range is slow, or when a server lies about supporting ranges, or when a
// connection dies at byte 900000 of a million. Those servers exist, they are
// not rare, and they cannot be summoned on demand from the real internet. So
// they are summoned here instead: every fault the engine is supposed to survive
// is a flag on Behavior, and every test that matters runs against this with no
// network involved and no timing luck required.
//
// Binds to 127.0.0.1 on port 0 and reports what it got, so a parallel test run
// never collides on a port.

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace siphon::test {

// Everything a served response can get wrong, one flag at a time.
struct Behavior {
    std::vector<uint8_t> body;
    std::string content_type = "application/octet-stream";
    std::string etag = "\"v1\"";
    std::string last_modified = "Wed, 21 Oct 2026 07:28:00 GMT";
    std::string content_disposition;   // empty: header not sent at all

    // --- ranges -------------------------------------------------------------
    // The two are separate on purpose. A server that advertises Accept-Ranges
    // and then ignores Range is the specific liar that silently corrupts a
    // parallel download, and it is only reachable with advertise=true,
    // honor=false.
    bool advertise_accept_ranges = true;
    bool honor_ranges            = true;
    bool send_content_length     = true;

    // --- transient failure ---------------------------------------------------
    int         fail_first_n     = 0;    // answer 429 to the first N requests
    std::string retry_after      = "0";  // seconds, as sent in Retry-After

    // --- transport faults -----------------------------------------------------
    // Close the connection this many bytes into the body. 0 disables. This is a
    // truncation the client can only notice by counting, which is the point.
    size_t drop_after_bytes = 0;
    // How many responses get truncated that way. 0 means every one of them --
    // a server that is simply broken. A positive number is the far more common
    // real thing: a CDN that drops some connections and serves the rest, which
    // a download manager is supposed to survive rather than report.
    int    drop_first_n = 0;
    // Drip the body out in chunks with a pause between them. One slow range is
    // what makes a static split lose to a dynamic one, so the test for that
    // needs to be able to produce exactly one.
    int    stall_ms_per_chunk = 0;
    size_t chunk_bytes        = 64 * 1024;
    // Apply the stall only to requests whose range starts at or after this
    // offset -- lets a test slow down precisely one segment of many.
    int64_t stall_from_offset = 0;
    // Take the request and close without answering at all. The one fault that
    // delivers no bytes however many times it is retried, which is what
    // separates "keep trying" from "give up" -- a truncated response still
    // carries the download forward, so it can never exercise that boundary.
    bool hang_up_on_request = false;

    // --- content-coding trap ----------------------------------------------------
    // gzip a *range* response. The bytes still arrive, the length still looks
    // plausible, and the file offsets they claim to be are now meaningless.
    bool gzip_ranged_responses = false;

    // --- mirrors and digests --------------------------------------------------
    // Sent as RFC 6249 `Link: <url>; rel=duplicate; pri=N`, in the order given.
    // A server that publishes other copies of the same response is handing a
    // download manager extra sources for nothing.
    std::vector<std::string> link_mirrors;
    // A decoy the engine must ignore: rel=describedby points at the metalink
    // *about* the file, which is not another copy of it.
    std::string link_describedby;
    // Sent as RFC 3230 `Digest: sha-256=<base64>`. Given as lowercase hex here;
    // the server does the encoding, so a test states what it means.
    std::string digest_sha256_hex;

    // --- redirects and auth -------------------------------------------------
    std::string redirect_to;      // non-empty: answer 302 to it first
    // 403 unless the request carries Cookie or Authorization. This is how the
    // browser-state-cloning path is proven end to end without a login page.
    bool require_auth = false;
};

// One request as the server saw it, for assertions about what the client sent.
struct RecordedRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;  // keys lowercased
    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
    bool has(const std::string& name) const { return headers.count(name) > 0; }
};

class TestServer {
public:
    explicit TestServer(Behavior behavior);
    ~TestServer();
    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    int port() const { return m_port; }
    std::string url(const std::string& path = "/file.bin") const;

    // Everything the server has been asked for, in order.
    std::vector<RecordedRequest> requests() const;
    size_t request_count() const;
    // How many requests carried a Range header -- the cheapest way to assert
    // that a download actually parallelised rather than merely finishing.
    size_t ranged_request_count() const;
    void clear_requests();

    // Swap behaviour mid-flight, for resume tests where the file must change
    // underneath the client between one run and the next.
    void set_behavior(Behavior behavior);

private:
    void accept_loop();
    void serve(int fd);

    mutable std::mutex m_mutex;
    Behavior m_behavior;
    std::vector<RecordedRequest> m_requests;
    int m_listen_fd = -1;
    int m_port = 0;
    std::atomic<bool> m_stop{false};
    std::atomic<int> m_served{0};
    std::atomic<int> m_dropped{0};
    std::thread m_thread;
};

// A deterministic body: byte at offset i is a function of i, so any misplaced
// write is detectable at the byte that is wrong rather than only by a whole-file
// hash. A file of all zeroes would let an off-by-one range pass.
std::vector<uint8_t> pattern_body(size_t size);
bool check_pattern(const std::vector<uint8_t>& data, size_t offset = 0);

}  // namespace siphon::test
