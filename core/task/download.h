#pragma once
// One file being downloaded.
//
// A Download owns its own curl_multi and runs it on one thread. Per-task rather
// than one engine-wide multi because every connection in a task goes to the
// same host: that is where connection reuse and HTTP/2 multiplexing actually
// pay, and it keeps a stalled host from sharing an event loop with a healthy
// one. It also means the aggregate rate of *this* file is measured in one
// place, which is what adaptive connection counts need.
//
// Threads: run() blocks on the caller's thread. The write callbacks fire on
// that same thread -- libcurl's multi interface is single-threaded by design --
// so the only cross-thread state is the pause/cancel flags and the progress
// snapshot, which are atomic.

#include "core/categories.h"
#include "core/segment/segment_map.h"
#include "core/store/output_file.h"
#include "core/task/transfer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace siphon::task {

// The browser's request, as the extension observed it. Replayed verbatim rather
// than reconstructed -- reconstruction is what the predecessor did and it is
// why most authenticated downloads still 403'd there.
struct RequestContext {
    std::vector<std::string> headers;   // "Name: value", sent as-is
    std::string cookie_file;            // Netscape jar; libcurl does the matching
};

struct DownloadSpec {
    std::string url;
    std::filesystem::path save_dir;
    std::string filename;               // empty: the server or the URL decides
    RequestContext context;

    // Connections to run. **0 means "measure it"** -- start small, add one at a
    // time and keep each only if it pays for itself. A positive value is taken
    // as an instruction and the ramp is left off, which is what a test or a
    // user with an opinion wants.
    int connections = 1;

    // File the download into a folder named for its kind -- Video, Programs and
    // so on under save_dir. The category is worked out from the *resolved*
    // filename, which is only known after the probe, so this is a request rather
    // than a directory.
    bool sort_by_type = false;

    // The user's changes to what those folders are called and to which kind an
    // extension belongs. Copied in rather than pointed at: prepare() runs on the
    // download's own thread and the daemon's copy is under a mutex, so a
    // reference here would be a lifetime problem and a lock-order problem at the
    // same time. Default-constructed means the built-in table, which is what
    // every test and every direct user of Download gets without asking.
    CategoryRules rules;

    // Bytes per second across every connection of this task. 0 is unlimited.
    // Shared out between connections and re-divided whenever the count changes,
    // so the *task* obeys the number rather than each connection separately --
    // which is what anyone setting it actually means.
    int64_t max_rate = 0;

    // Never split a segment into pieces smaller than this. Below roughly a
    // megabyte a new connection spends more time on DNS, TCP and TLS than on
    // bytes, so the split makes the download slower.
    int64_t min_split = 1 << 20;

    // How many times in a row a connection may die without the task gaining a
    // single byte before the download is called failed. Not a cap on retries: a
    // download that is still moving resets this every time it moves, so an
    // eight-hour transfer over a flaky CDN can lose a connection a thousand
    // times and still finish. It bounds futility, not effort. 0 restores the old
    // behaviour of failing the whole task on the first transport error, which
    // only a test wants.
    int max_futile_retries = 8;

    // --- which engine, and what only the other one reads --------------------
    //
    // One spec for both kinds rather than two that overlap in nine fields out of
    // eleven. url, save_dir, filename, max_rate, sort_by_type and rules mean the
    // same thing to either engine; the rest are read by one and ignored by the
    // other, which is stated here so nobody goes looking for the code that
    // applies `connections` to a subprocess.
    TaskKind kind = TaskKind::Http;

    // Media only. Empty means yt-dlp as found on PATH -- a path here is what
    // lets a test drive the whole subprocess machinery against a stand-in that
    // needs no network.
    std::string media_program;
    // Media only. Passed to --format; empty leaves yt-dlp's own default, which
    // is the right answer far more often than anything this daemon could pick.
    std::string media_format;

    // Push only. The page's own word for what the bytes are; the last resort for
    // naming a file whose URL carries no name at all.
    std::string content_type;
    // Push only. What the client says is coming, or -1 when it does not know --
    // a stream read from a blob need not have a length. Only a claim: what
    // actually arrives is what the file ends up being.
    int64_t push_size = -1;

    // --- more than one place to get it from ---------------------------------

    // Other URLs serving the same bytes, best first. `url` stays the one that
    // gets probed: the size and validators have to come from somewhere, and
    // taking them from a mirror would mean trusting a mirror to describe the
    // file. A mirror that disagrees about the size is dropped rather than
    // believed.
    std::vector<std::string> mirrors;

    // Lowercase hex SHA-256 the finished file must have. Empty means nobody
    // published one. Checked by re-reading the file at the end -- segments
    // arrive out of order, so there is no way to hash as it is written.
    std::string expected_sha256;

    // Follow a Metalink at `url` instead of downloading it. Off by default: a
    // .metalink is a real file and someone may simply want it.
    bool follow_metalink = false;
};

struct ProbeResult {
    std::string final_url;
    int64_t total = -1;                 // -1: the server would not say
    bool ranges = false;                // proven by a 206, not by a header
    std::string etag;
    std::string last_modified;
    std::string content_type;
    std::string filename;               // already sanitised to one component

    // The server answered with a web page and never named a file, and the URL
    // did not ask for one either. Almost always means the URL was a page about a
    // download rather than the download -- a video page, a release page, a
    // download-starts-in-5-seconds interstitial -- and saving it produces a few
    // hundred KB of HTML named after the last path component.
    bool looks_like_a_page = false;

    // Other copies of this exact response, from RFC 6249 `Link: rel=duplicate`.
    std::vector<std::string> mirrors;
    // From RFC 3230 `Digest: sha-256=...`, lowercase hex. Empty when the server
    // sent none, or sent only algorithms this does not check.
    std::string sha256;
    // The response is a Metalink document describing the real download rather
    // than the download itself.
    bool is_metalink = false;
};

class Download : public Transfer {
public:
    explicit Download(DownloadSpec spec);
    ~Download() override;
    Download(const Download&) = delete;
    Download& operator=(const Download&) = delete;

    // Ask the server what it will actually do. Not a HEAD: a real GET of
    // `Range: bytes=0-0`, because Accept-Ranges is advisory and a server that
    // answers 200 with the whole body to a ranged request will silently corrupt
    // every parallel download. A 206 with a coherent Content-Range is the only
    // evidence accepted.
    std::expected<ProbeResult, std::string> probe();

    // Create the output file and the segment map. Uses the probe result, taking
    // one if `probe()` has not been called.
    std::expected<void, std::string> prepare() override;

    // Run to completion, pause or failure. Blocking.
    Outcome run(std::string& error) override;

    // Changeable while running: the manager re-divides a global limit whenever
    // the set of running tasks changes, and a limit that only applied at start
    // would be wrong the moment a second download began.
    void set_max_rate(int64_t bytes_per_sec) override;

    void request_pause() override { m_pause.store(true, std::memory_order_relaxed); }
    void request_cancel() override { m_cancel.store(true, std::memory_order_relaxed); }

    Progress progress() const override;

    // Write the control file now. Called periodically by run() and at pause;
    // exposed so a daemon shutting down can persist before it exits.
    void save_state() override;

    // True when prepare() picked up a previous run rather than starting fresh.
    bool resumed() const { return m_resuming; }
    // True when the server answered 429 or 503 at some point and the ramp
    // backed off because of it.
    bool was_throttled() const { return m_throttled; }
    const std::filesystem::path& output_path() const override { return m_output_path; }
    const ProbeResult& probe_result() const { return m_probe; }
    segment::SegmentMap* segments() { return m_map.get(); }

    // Restore an interrupted download instead of starting one. Must be called
    // before prepare(); the caller is responsible for having checked that the
    // validators still match.
    void resume_from(const std::vector<segment::SegmentState>& state);

    // How many connections died and were retried over this run. Reported so a
    // download that finished after a fight does not look identical to one that
    // sailed through.
    int retries() const { return m_retries_total; }

private:
    struct Conn;

    // A segment whose connection died, waiting out its backoff before another
    // one is put on it. Deferred rather than reconnected on the spot so that a
    // host which has stopped answering is not hammered ten times a second, and
    // so the other segments keep transferring while this one waits.
    struct Retry {
        segment::Segment* seg;
        std::chrono::steady_clock::time_point due;
    };

    // One place the file can be fetched from, and how it has behaved. Mirrors
    // are not equal and do not stay equal: the point of having several is that a
    // bad one stops being used without the download noticing.
    struct Mirror {
        std::string url;
        int failures = 0;      // consecutive; reset by any byte that arrives
        int in_flight = 0;     // connections currently on it
        bool usable = true;    // false once it has failed enough to stop trying
    };

    void configure(void* easy, const Conn& conn) const;
    bool add_connection(segment::Segment* seg);
    void remove_connection(Conn* conn);
    // Queue `seg` for another attempt, backing off further each consecutive time
    // the task fails to gain ground. Returns false when the futility budget is
    // spent, which is the caller's signal to fail the download.
    bool schedule_retry(segment::Segment* seg, const std::string& why);
    // Put connections back on whichever retries have come due.
    void start_due_retries(std::chrono::steady_clock::time_point now);
    // Re-divide the task's rate limit across the connections it has now.
    void apply_rate_limit();
    static size_t write_cb(char* data, size_t size, size_t nmemb, void* userdata);

    DownloadSpec m_spec;
    ProbeResult m_probe;
    bool m_probed = false;
    bool m_resuming = false;
    std::vector<segment::SegmentState> m_resume_state;

    std::unique_ptr<segment::SegmentMap> m_map;
    store::OutputFile m_file;
    std::filesystem::path m_output_path;

    void* m_multi = nullptr;
    std::vector<std::unique_ptr<Conn>> m_conns;

    std::atomic<bool> m_pause{false};
    std::atomic<bool> m_cancel{false};
    std::atomic<int64_t> m_downloaded{0};
    std::atomic<double> m_rate{0};
    std::atomic<int64_t> m_max_rate{0};
    // What was last pushed into the handles, so an unchanged limit costs
    // nothing on a loop that turns ten times a second.
    int64_t m_applied_rate = -1;
    size_t m_applied_conns = 0;
    std::string m_failure;   // set by a write callback, which cannot throw
    bool m_throttled = false;
    // Consecutive connections that died having received nothing while the
    // download as a whole was moving. Two is a server capping concurrency
    // silently rather than a link that dropped; see the note at the check.
    int m_starved = 0;

    // Read a whole small document -- a Metalink, never a download. Bounded,
    // because this is content from the network being held in memory, and a
    // server answering a .meta4 request with a film should fail rather than
    // succeed slowly.
    std::expected<std::string, std::string> fetch_document(const std::string& url,
                                                           size_t limit);
    // Replace this download's URL and mirrors with what a Metalink says. Returns
    // an error only when the document was fetched and turned out unusable --
    // having followed something that is not a Metalink is worth reporting, since
    // the alternative is saving XML under the name of the file it describes.
    std::expected<void, std::string> follow_metalink();

    // A segment with bytes left that nothing is currently fetching and nothing
    // is waiting to retry. Segments get stranded in two ordinary ways: the tuner
    // removes a connection that stopped paying for itself, and a resumed
    // download restores more incomplete segments than it opens connections for.
    // `steal` cannot recover either, because it only ever splits the largest
    // segment -- and at the end of a download nothing is large enough to split,
    // which is why this surfaces as a failure at 99% rather than at 10%.
    segment::Segment* orphaned_segment() const;

    // Pick the mirror a new connection should use: fewest connections on it,
    // ties broken by the order they were given, which is priority order.
    // Returns null only when every mirror has been written off.
    Mirror* choose_mirror();
    // Re-read the finished file and compare it with the published digest.
    // Empty on success; the reason on failure.
    std::string verify_digest();

    std::vector<Mirror> m_mirrors;
    // Followed at most once. A Metalink whose URL points at another Metalink is
    // either a mistake or someone playing, and neither deserves a loop.
    bool m_followed_metalink = false;
    std::vector<Retry> m_pending;
    // Consecutive retries that bought nothing. Reset the moment the task gains a
    // byte from any connection, which is what makes the budget a futility
    // measure rather than a retry count.
    int m_futile = 0;
    int64_t m_bytes_at_retry = -1;
    int m_retries_total = 0;
    // Kept so the eventual failure names what actually went wrong instead of
    // "gave up", which tells nobody anything.
    std::string m_last_transport_error;
};

// Whether a curl result is worth another attempt. Transport-level trouble --
// timeouts, resets, a connection that died mid-file -- says nothing about
// whether the download can succeed, only that this connection stopped. A
// malformed URL or a rejected certificate will fail identically forever.
// Exposed for the tests; there is no other reason it is not static.
bool is_retryable_curl_error(int curl_code);

// file.zip -> file (1).zip when file.zip already exists. Kept out of the class
// so it can be tested without a server.
std::filesystem::path unique_path(const std::filesystem::path& desired);

}  // namespace siphon::task
