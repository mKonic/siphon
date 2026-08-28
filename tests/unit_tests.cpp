// Host unit tests. These carry the weight of the suite -- the handful of
// end-to-end runs against a real Chrome exist only to prove what a real Chrome
// can prove, and nothing else should be waiting on a browser to run.
//
//   ./bin/Release/siphon-tests            run everything
//   ./bin/Release/siphon-tests --list     name the areas
//   ./bin/Release/siphon-tests proto      run one

#include "core/categories.h"
#include "core/platform/platform.h"
#include "core/client.h"
#include "core/ipc.h"
#include "core/log.h"
#include "daemon/manager.h"
#include "daemon/session.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"
#include "core/http/cookie_jar.h"
#include "core/http/headers.h"
#include "core/segment/segment_map.h"
#include "core/store/sidecar.h"
#include "core/task/rate_meter.h"
#include "core/task/tuner.h"
#include "core/task/download.h"
#include "core/task/media_download.h"
#include "core/task/push_receive.h"
#include "core/base64.h"
#include "core/hash/sha256.h"
#include "core/metalink.h"
#include "tests/http_server.h"

#include <chrono>
#include <format>
#include <fstream>
#include <random>
#include <mutex>
#include <latch>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <curl/curl.h>

#include <sys/socket.h>
#include <unistd.h>

using nlohmann::json;
namespace P = siphon::proto;
using namespace siphon;

static int g_fail = 0, g_run = 0;

#define CHECK(cond) do {                                                \
    g_run++;                                                            \
    if (!(cond)) { g_fail++;                                            \
        std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

// ---------------------------------------------------------------------------
// proto -- framing and the version arithmetic every peer depends on
// ---------------------------------------------------------------------------
static void area_proto() {
    // The packed form is what goes on the wire; the string form is what goes in
    // front of a person. A change to one without the other is exactly the bug
    // this pins down.
    CHECK(P::kVersion == P::kVersionMajor * 100 + P::kVersionMinor * 10 + P::kVersionPatch);
    CHECK(P::version_string(100) == "1.0.0");
    CHECK(P::version_string(123) == "1.2.3");
    // Not a literal: the protocol is supposed to move. What must hold is that
    // the packed form and the printed form agree, whatever it currently is.
    CHECK(P::version_string(P::kVersion) ==
          std::format("{}.{}.{}", P::kVersionMajor, P::kVersionMinor, P::kVersionPatch));

    // Feature IDs are an append-only list and the count is derived from it.
    // Someone inserting a new feature in the middle renumbers every feature
    // after it, silently changing what an older peer thinks it is asking for --
    // so the identity of each existing ID is asserted, not just the count.
    CHECK((uint32_t)P::Feature::HttpDownload == 0);
    CHECK((uint32_t)P::Feature::Resume == 1);
    CHECK((uint32_t)P::Feature::DynamicSegments == 2);
    CHECK((uint32_t)P::Feature::HeaderReplay == 3);
    CHECK((uint32_t)P::Feature::SpeedLimit == 4);
    CHECK((uint32_t)P::Feature::Persistence == 5);
    CHECK((uint32_t)P::Feature::CredentialRefresh == 6);
    CHECK((uint32_t)P::Feature::CategoryFolders == 7);
    CHECK((uint32_t)P::Feature::CategoryRules == 8);
    // The count is derived and is expected to grow; the ids above are not and
    // must never move. Asserting the count against a literal would just be a
    // line to edit every time, so assert what it is instead.
    CHECK(P::kFeatureCount == (uint32_t)P::Feature::Count);
    CHECK(P::kFeatureCount >= 6);

    // Chrome's ceiling is not ours to choose; if this ever changes it is
    // because Chrome changed, and that should be a deliberate edit.
    CHECK(P::kMaxFrameToBrowser == 1024u * 1024u);
    CHECK(P::kMaxFrameFromBrowser == 64u * 1024u * 1024u);

    // A frame survives a round trip through a real socket, including the empty
    // body and a body containing NUL -- JSON will not produce a NUL, but the
    // relay forwards bytes it never parses, so the framing must not care.
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    const std::vector<std::string> bodies = {
        "", "{}", "{\"type\":\"ping\"}",
        std::string("with\0nul", 8),
        std::string(70000, 'x'),   // larger than a pipe buffer: forces a partial
    };                             // write and then a partial read, which is the
                                   // case a naive read()/write() pair gets wrong
    std::thread writer([&] {
        for (const auto& b : bodies) P::write_frame(sv[0], b);
        ::close(sv[0]);
    });

    for (const auto& expect : bodies) {
        std::string got;
        CHECK(P::read_frame(sv[1], got) == P::FrameResult::Ok);
        CHECK(got == expect);
    }
    // After the writer closes, the next read is a clean end of stream, not an
    // error -- that distinction is how siphon-host knows Chrome closed the port
    // rather than that something broke.
    std::string tail;
    CHECK(P::read_frame(sv[1], tail) == P::FrameResult::Closed);

    writer.join();
    ::close(sv[1]);

    // An oversized frame is refused rather than truncated. Truncating would put
    // a valid-looking length in front of a short body and desynchronise the
    // stream for every message after it.
    int sv2[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    CHECK(P::write_frame(sv2[0], std::string(64, 'y'), 16) == P::FrameResult::TooLarge);
    ::close(sv2[0]);
    ::close(sv2[1]);
}

// ---------------------------------------------------------------------------
// socket -- where the control socket lives
// ---------------------------------------------------------------------------
static void area_socket() {
    const char* saved = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved_copy = saved ? saved : "";

    ::setenv("XDG_RUNTIME_DIR", "/run/user/1234", 1);
    CHECK(P::socket_path() == "/run/user/1234/siphon/sock");

    // No XDG_RUNTIME_DIR is a real configuration (a bare ssh session, a
    // container), and the fallback must not be a fixed path in a
    // world-writable directory that another user could occupy first.
    ::unsetenv("XDG_RUNTIME_DIR");
    const std::string fallback = P::socket_path();
    CHECK(fallback.starts_with("/tmp/siphon-"));
    CHECK(fallback.ends_with("/sock"));
    CHECK(fallback.find(std::to_string(::getuid())) != std::string::npos);

    if (!saved_copy.empty()) ::setenv("XDG_RUNTIME_DIR", saved_copy.c_str(), 1);

    // A path past sun_path's 108 bytes must fail loudly. Silently truncating
    // binds a socket somewhere nobody is looking.
    const std::string too_long = "/tmp/" + std::string(200, 'd') + "/sock";
    auto r = ipc::listen_at(too_long);
    CHECK(!r.ok());
    CHECK(r.error.find("too long") != std::string::npos);

    // Bind, connect, and refuse to remove a socket somebody is listening on.
    const std::string dir = std::filesystem::temp_directory_path() /
                            ("siphon-test-" + std::to_string(::getpid()));
    const std::string path = dir + "/sock";

    auto listener = ipc::listen_at(path);
    CHECK(listener.ok());
    if (listener.ok()) {
        CHECK(std::filesystem::exists(path));
        // The directory, not the socket file, is what actually keeps other
        // users out -- so that is what is asserted.
        CHECK((std::filesystem::status(dir).permissions() &
               (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
              std::filesystem::perms::none);

        // start_daemon=false: a test must never shell out to systemctl.
        auto conn = ipc::connect_to(path, false);
        CHECK(conn.ok());
        if (conn.ok()) {
            // Not "what uid is the peer" -- a uid means nothing on Windows and
            // no caller wants the number for any other purpose. The question
            // the daemon actually asks is this one.
            CHECK(ipc::peer_is_self(conn.handle));
            plat::close_handle(conn.handle);
        }

        // A second listener on a live socket must refuse rather than unlink the
        // first one's socket out from under it -- which would leave a daemon
        // listening on a path no client can reach.
        auto second = ipc::listen_at(path);
        CHECK(!second.ok());
        CHECK(second.error.find("already listening") != std::string::npos);
        if (second.ok()) plat::close_handle(second.handle);

        plat::close_handle(listener.handle);
    }

    // A daemon that owns its endpoint removes it on the way out -- but only if
    // the thing at that path is still the one it bound.
    //
    // Found by running it, not by reading it: a siphond started by hand owned
    // its socket, `systemctl --user enable --now siphond.socket` then bound a
    // second socket at the same path, and stopping the first one deleted
    // systemd's live socket. Every client afterwards got ENOENT from a daemon
    // that was running perfectly well.
    {
        auto ours = ipc::listen_at(path);
        CHECK(ours.ok());
        if (ours.ok()) {
            const uint64_t our_stamp = ipc::endpoint_stamp(path);
            CHECK(our_stamp != 0);

            // Somebody else replaces the socket at that path, exactly as
            // systemd does when its unit is enabled under a running daemon.
            std::error_code ec;
            std::filesystem::remove(path, ec);
            auto theirs = ipc::listen_at(path);
            CHECK(theirs.ok());
            const uint64_t their_stamp = ipc::endpoint_stamp(path);
            CHECK(their_stamp != our_stamp);

            ipc::remove_endpoint_if_ours(path, our_stamp);
            CHECK(std::filesystem::exists(path));   // not ours; must survive

            // And the ordinary case still removes it -- the half that broke
            // when this check was first written against the wrong identity.
            ipc::remove_endpoint_if_ours(path, their_stamp);
            CHECK(!std::filesystem::exists(path));

            if (theirs.ok()) plat::close_handle(theirs.handle);
            plat::close_handle(ours.handle);
        }
    }

    // Nothing listening any more: the leftover file is stale and may be
    // removed. This is the other half of the pair above, and getting the two
    // confused in either direction breaks the daemon.
    auto relisten = ipc::listen_at(path);
    CHECK(relisten.ok());
    if (relisten.ok()) plat::close_handle(relisten.handle);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// dispatch -- the request surface, without a socket in the way
// ---------------------------------------------------------------------------
static void area_dispatch() {
    // ping answers with everything a client needs to decide whether it is
    // talking to a daemon it understands.
    json ping;
    ping["type"] = "ping";
    ping["id"] = 7;
    json r = daemon::dispatch(ping);
    CHECK(r["ok"] == true);
    CHECK(r["id"] == 7);
    CHECK(r["app"] == "siphond");
    CHECK(r["protocol"] == P::kVersion);
    CHECK(r["features"] == P::kFeatureCount);
    CHECK(r["build"] == kBuild);
    // A bare ping claiming nothing about itself is not a mismatch.
    CHECK(!r.contains("mismatch"));

    // The id is echoed verbatim, whatever it is. The extension picks its own
    // ids and there is no reason for the daemon to have an opinion about them.
    json str_id;
    str_id["type"] = "ping";
    str_id["id"] = "abc";
    CHECK(daemon::dispatch(str_id)["id"] == "abc");

    // --- add: what it refuses -----------------------------------------------
    {
        json bad;
        bad["type"] = "add";
        bad["id"] = 1;
        CHECK(daemon::dispatch(bad)["ok"] == false);
        CHECK(daemon::dispatch(bad)["error"].get<std::string>().find("url")
              != std::string::npos);

        // A file:// URL here would be the extension asking the daemon to copy a
        // local path, which is not what any of this is for.
        for (const char* url : {"file:///etc/passwd", "scp://host/x", "ftp://h/x"}) {
            json scheme;
            scheme["type"] = "add";
            scheme["id"] = 2;
            scheme["url"] = url;
            const json reply = daemon::dispatch(scheme);
            CHECK(reply["ok"] == false);
            CHECK(reply["error"].get<std::string>().find("scheme") != std::string::npos);
        }
    }

    // --- the task verbs on a task that does not exist -----------------------
    for (const char* verb : {"pause", "resume", "cancel", "remove"}) {
        json req;
        req["type"] = verb;
        req["id"] = 3;
        req["task"] = 999999;
        const json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == false);
        CHECK(reply["error"].get<std::string>().find("no task") != std::string::npos);

        // Naming no task at all is a different mistake and says so.
        json missing;
        missing["type"] = verb;
        missing["id"] = 4;
        CHECK(daemon::dispatch(missing)["ok"] == false);
        CHECK(daemon::dispatch(missing)["error"].get<std::string>().find("task")
              != std::string::npos);
    }

    // --- list is always answerable, even with nothing in it -----------------
    {
        json req;
        req["type"] = "list";
        req["id"] = 5;
        const json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == true);
        CHECK(reply["tasks"].is_array());
    }

    // subscribe needs the socket the pushes go to, so the pure dispatcher
    // refuses it rather than pretending to have subscribed anyone.
    {
        json req;
        req["type"] = "subscribe";
        req["id"] = 6;
        CHECK(daemon::dispatch(req)["ok"] == false);
    }

    json unknown;
    unknown["type"] = "frobnicate";
    CHECK(daemon::dispatch(unknown)["ok"] == false);
    CHECK(daemon::dispatch(unknown)["error"].get<std::string>()
              .find("unknown message type") != std::string::npos);

    // Junk must produce an answer, not a crash. The peer on the other end may
    // be a browser extension whose only view of the problem is this string.
    json no_type;
    no_type["id"] = 3;
    CHECK(daemon::dispatch(no_type)["ok"] == false);
    CHECK(daemon::dispatch(json::array())["ok"] == false);
    CHECK(daemon::dispatch(json("hello"))["ok"] == false);
}

// ---------------------------------------------------------------------------
// version -- the mismatch message, which is the only part a user ever sees
// ---------------------------------------------------------------------------
static void area_version() {
    // Agreement is silence.
    CHECK(daemon::version_complaint(kBuild, P::kVersion, "cli").empty());
    // A client that claims nothing is not a mismatch -- `siphon ping` from a
    // shell script is allowed to be terse.
    CHECK(daemon::version_complaint(0, 0, "unknown").empty());
    // Same protocol, different build is the normal state of two artifacts that
    // ship separately. That is the entire reason the axes are independent, so
    // it must not produce a warning.
    CHECK(daemon::version_complaint(10500, P::kVersion, "extension", 10400).empty());

    // --- both build numbers known: name the side that is behind -------------
    {
        const std::string client_behind =
            daemon::version_complaint(10400, P::kVersion - 1, "extension", 10500);
        CHECK(!client_behind.empty());
        CHECK(client_behind.find("Chrome extension") != std::string::npos);
        CHECK(client_behind.find("reload") != std::string::npos);

        const std::string daemon_behind =
            daemon::version_complaint(10500, P::kVersion + 1, "extension", 10400);
        CHECK(!daemon_behind.empty());
        CHECK(daemon_behind.find("rebuild and restart siphond") != std::string::npos);
    }

    // --- a build number of 0 must never be compared -------------------------
    // 0 means "this build does not know what it is". Comparing against it is
    // exactly the mistake the sentinel exists to prevent: it once declared a
    // newer daemon out of date because the daemon was built outside a git tree
    // and the client was not. So when either side is unknown, say they
    // disagree and name both remedies rather than confidently blaming one.
    {
        const std::string unknown_daemon =
            daemon::version_complaint(10500, P::kVersion + 1, "extension", 0);
        CHECK(!unknown_daemon.empty());
        CHECK(unknown_daemon.find("neither build number is known") != std::string::npos);
        CHECK(unknown_daemon.find("is out of date;") == std::string::npos);

        const std::string unknown_client =
            daemon::version_complaint(0, P::kVersion + 1, "extension", 10500);
        CHECK(!unknown_client.empty());
        CHECK(unknown_client.find("neither build number is known") != std::string::npos);
    }

    // Each client kind names itself, because "the client is out of date" is not
    // an instruction anyone can follow.
    CHECK(daemon::version_complaint(1, 999, "cli", 2).find("siphon CLI") != std::string::npos);
    CHECK(daemon::version_complaint(1, 999, "gui", 2).find("siphon GUI") != std::string::npos);

    // The build number formula lives in scripts/version.sh and is generated
    // into a header. 0 is the deliberate sentinel; any other value must be a
    // real one. KernelSU's equivalent fallback was 16, which reads like a
    // version and produced mismatch reports nobody could interpret.
    CHECK(kBuild == 0 || kBuild >= 10000);
    CHECK(std::strlen(kVersionName) > 0);
}

// ---------------------------------------------------------------------------
// log -- the redaction rule
// ---------------------------------------------------------------------------
static void area_log() {
    // siphon handles session cookies and bearer tokens by design. A log line
    // that quotes one turns a convenience feature into a credential leak that
    // outlives the session, so the value must not appear at any length.
    const std::string secret = "sessionid=8f3a9c2b1d4e; token=hunter2";
    const std::string line = redact("Cookie", secret);
    CHECK(line.find("hunter2") == std::string::npos);
    CHECK(line.find("8f3a9c2b") == std::string::npos);
    CHECK(line.find("Cookie") != std::string::npos);
    CHECK(line.find(std::to_string(secret.size())) != std::string::npos);
    // An empty value is still reported rather than skipped: "the header was
    // there and it was empty" and "the header was missing" are different bugs.
    CHECK(redact("Authorization", "") == "Authorization: <0 bytes>");
}

// ---------------------------------------------------------------------------
// server -- the fault injector itself
//
// Everything below this point in the suite trusts the test server to misbehave
// in exactly the way it was asked to. A fault injector that silently does not
// inject is worse than no test at all: it turns every downstream test green for
// the wrong reason. So the faults are proven here first, with libcurl driving
// them directly rather than through any siphon code.
// ---------------------------------------------------------------------------
namespace {

struct CurlFetch {
    long status = 0;
    std::string body;
    std::string headers;
    CURLcode code = CURLE_OK;
};

size_t collect(char* p, size_t sz, size_t n, void* ud) {
    static_cast<std::string*>(ud)->append(p, sz * n);
    return sz * n;
}

CurlFetch fetch(const std::string& url, const std::string& range = {},
                const std::vector<std::string>& extra_headers = {}) {
    CurlFetch out;
    CURL* c = curl_easy_init();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out.body);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, collect);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &out.headers);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    // The gzip trap only works if curl is NOT asked to decode transparently --
    // the engine will send identity for the same reason.
    if (!range.empty()) curl_easy_setopt(c, CURLOPT_RANGE, range.c_str());
    curl_slist* list = nullptr;
    for (const auto& h : extra_headers) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    out.code = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out.status);
    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(c);
    return out;
}

}  // namespace

static void area_server() {
    using namespace siphon::test;

    // The body is a function of the offset, so a range served from the wrong
    // place is a wrong byte rather than merely a different hash.
    const auto body = pattern_body(1 << 16);
    CHECK(check_pattern(body));
    CHECK(!check_pattern(body, 1));   // shifted by one must NOT validate

    // --- ordinary serving, and a real range ---------------------------------
    {
        Behavior b;
        b.body = body;
        b.content_disposition = "attachment; filename=\"hello.bin\"";
        TestServer s(b);

        auto full = fetch(s.url());
        CHECK(full.status == 200);
        CHECK(full.body.size() == body.size());
        CHECK(full.headers.find("Accept-Ranges: bytes") != std::string::npos);
        CHECK(full.headers.find("hello.bin") != std::string::npos);

        auto part = fetch(s.url(), "100-199");
        CHECK(part.status == 206);
        CHECK(part.body.size() == 100);
        CHECK(part.headers.find("Content-Range: bytes 100-199/65536") != std::string::npos);
        // The bytes must be the ones that live at offset 100, not the first 100.
        CHECK(check_pattern({part.body.begin(), part.body.end()}, 100));

        // An open-ended range runs to the end of the file.
        auto tail = fetch(s.url(), "65500-");
        CHECK(tail.status == 206);
        CHECK(tail.body.size() == 36);

        CHECK(s.ranged_request_count() == 2);
        CHECK(s.request_count() == 3);
    }

    // --- the liar: advertises ranges, ignores them --------------------------
    // This is the single most dangerous server for a parallel downloader, and
    // the reason PLAN item 4 exists. It must answer 200 with the whole body.
    {
        Behavior b;
        b.body = body;
        b.advertise_accept_ranges = true;
        b.honor_ranges = false;
        TestServer s(b);

        auto r = fetch(s.url(), "100-199");
        CHECK(r.status == 200);
        CHECK(r.body.size() == body.size());   // asked for 100, got 65536
        CHECK(r.headers.find("Accept-Ranges: bytes") != std::string::npos);
        CHECK(r.headers.find("Content-Range") == std::string::npos);
    }

    // --- honest refusal -----------------------------------------------------
    {
        Behavior b;
        b.body = body;
        b.advertise_accept_ranges = false;
        b.honor_ranges = false;
        TestServer s(b);
        auto r = fetch(s.url(), "0-99");
        CHECK(r.status == 200);
        CHECK(r.headers.find("Accept-Ranges") == std::string::npos);
    }

    // --- gzipped range: bytes arrive, offsets become meaningless ------------
    {
        Behavior b;
        b.body = body;
        b.gzip_ranged_responses = true;
        TestServer s(b);

        auto r = fetch(s.url(), "1000-1999");
        CHECK(r.status == 206);
        CHECK(r.headers.find("Content-Encoding: gzip") != std::string::npos);
        // The payload is compressed, so it is neither 1000 bytes nor the right
        // bytes -- writing it at offset 1000 would corrupt the file silently.
        CHECK(r.body.size() != 1000);
        CHECK(!check_pattern({r.body.begin(), r.body.end()}, 1000));
    }

    // --- 429 then success ---------------------------------------------------
    {
        Behavior b;
        b.body = body;
        b.fail_first_n = 2;
        b.retry_after = "1";
        TestServer s(b);

        CHECK(fetch(s.url()).status == 429);
        auto second = fetch(s.url());
        CHECK(second.status == 429);
        CHECK(second.headers.find("Retry-After: 1") != std::string::npos);
        CHECK(fetch(s.url()).status == 200);   // third one goes through
    }

    // --- truncation mid-body ------------------------------------------------
    // The response promises Content-Length and then delivers less. curl reports
    // a partial transfer; an engine that trusts the promise writes a short file
    // and calls it done.
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 4096;
        b.chunk_bytes = 1024;
        TestServer s(b);

        auto r = fetch(s.url());
        CHECK(r.body.size() == 4096);
        CHECK(r.code == CURLE_PARTIAL_FILE || r.code == CURLE_RECV_ERROR);
    }

    // --- auth gate ----------------------------------------------------------
    // How the browser-state-cloning path gets proven without a login page.
    {
        Behavior b;
        b.body = body;
        b.require_auth = true;
        TestServer s(b);

        CHECK(fetch(s.url()).status == 403);
        CHECK(fetch(s.url(), {}, {"Cookie: session=abc"}).status == 200);
        CHECK(fetch(s.url(), {}, {"Authorization: Bearer t"}).status == 200);

        // and the server records what it actually received, which is what the
        // header-replay tests will assert against
        auto reqs = s.requests();
        CHECK(reqs.size() == 3);
        CHECK(reqs[1].header("cookie") == "session=abc");
        CHECK(reqs[2].header("authorization") == "Bearer t");
        CHECK(!reqs[0].has("cookie"));
    }

    // --- redirect -----------------------------------------------------------
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        Behavior rb;
        rb.body = body;
        rb.redirect_to = s.url("/redirected");
        TestServer redirector(rb);

        CURL* c = curl_easy_init();
        std::string got;
        curl_easy_setopt(c, CURLOPT_URL, redirector.url().c_str());
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &got);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
        CHECK(curl_easy_perform(c) == CURLE_OK);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(c);
        CHECK(status == 200);
        CHECK(got.size() == body.size());
    }

    // --- a stalled range, which is the whole reason dynamic segmentation
    // exists. One range crawls while another finishes instantly.
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 30;
        b.chunk_bytes = 1024;
        b.stall_from_offset = 32768;   // only the second half is slow
        TestServer s(b);

        const auto t0 = std::chrono::steady_clock::now();
        auto fast = fetch(s.url(), "0-1023");
        const auto t1 = std::chrono::steady_clock::now();
        auto slow = fetch(s.url(), "32768-40959");   // 8 chunks, ~7 stalls
        const auto t2 = std::chrono::steady_clock::now();

        CHECK(fast.status == 206);
        CHECK(slow.status == 206);
        const auto fast_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        const auto slow_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
        CHECK(slow_ms > fast_ms);
        CHECK(slow_ms >= 150);   // generous: the point is that it is much slower
    }
}

// ---------------------------------------------------------------------------
// headers -- the parsing that decides what lands on disk
// ---------------------------------------------------------------------------
static void area_headers() {
    using namespace siphon::http;

    // --- header lookup ------------------------------------------------------
    const std::string block =
        "HTTP/1.1 206 Partial Content\r\n"
        "Content-Type: application/zip\r\n"
        "ETag: \"abc123\"\r\n"
        "content-range: bytes 0-0/4096\r\n\r\n";
    CHECK(header_value(block, "Content-Type") == "application/zip");
    CHECK(header_value(block, "content-type") == "application/zip");   // case-insensitive
    CHECK(header_value(block, "Content-Range") == "bytes 0-0/4096");
    CHECK(!header_value(block, "Content-Disposition").has_value());
    // After a redirect curl concatenates header blocks; the last value is the
    // one that describes the response the body came with.
    CHECK(header_value("ETag: \"old\"\r\nETag: \"new\"\r\n", "ETag") == "\"new\"");

    // --- Content-Disposition, RFC 6266 --------------------------------------
    CHECK(filename_from_content_disposition("attachment; filename=\"report.pdf\"")
              == "report.pdf");
    CHECK(filename_from_content_disposition("attachment; filename=report.pdf")
              == "report.pdf");
    CHECK(filename_from_content_disposition("inline") == std::nullopt);
    // The extended form wins when both are present -- that is the spec's rule,
    // and it exists because the plain form cannot carry non-ASCII, so a server
    // sending both is sending the correct name in the starred one.
    CHECK(filename_from_content_disposition(
              "attachment; filename=\"naive.bin\"; filename*=UTF-8''na%C3%AFve.bin")
          == "na\xC3\xAFve.bin");
    // Order must not matter.
    CHECK(filename_from_content_disposition(
              "attachment; filename*=UTF-8''na%C3%AFve.bin; filename=\"naive.bin\"")
          == "na\xC3\xAFve.bin");
    // A semicolon inside quotes is part of the value, not a parameter break.
    CHECK(filename_from_content_disposition("attachment; filename=\"a;b.txt\"")
              == "a;b.txt");

    // --- filenames from URLs ------------------------------------------------
    CHECK(filename_from_url("https://h/a/b/file.zip") == "file.zip");
    CHECK(filename_from_url("https://h/a/file.zip?token=x&y=z") == "file.zip");
    CHECK(filename_from_url("https://h/a/file.zip#frag") == "file.zip");
    CHECK(filename_from_url("https://h/a/na%C3%AFve.bin") == "na\xC3\xAFve.bin");
    // No path at all must not yield the hostname as a filename.
    CHECK(filename_from_url("https://example.com") == std::nullopt);
    CHECK(filename_from_url("https://example.com/") == std::nullopt);

    // --- safe_filename: a server choosing a path on your disk ---------------
    CHECK(safe_filename("file.zip") == "file.zip");
    CHECK(safe_filename("../../../etc/passwd") == "passwd");
    CHECK(safe_filename("/etc/shadow") == "shadow");
    CHECK(safe_filename("..\\..\\windows\\system32\\x.dll") == "x.dll");
    CHECK(safe_filename("..") == "download");
    CHECK(safe_filename(".") == "download");
    CHECK(safe_filename("") == "download");
    CHECK(safe_filename("   ") == "download");
    // Trailing dots and spaces are stripped; a name that is only dots is not a
    // name.
    CHECK(safe_filename("report.pdf...") == "report.pdf");
    // A leading dash turns the filename into an option for whatever the user
    // runs on it next.
    CHECK(safe_filename("-rf") == "rf");
    // Everything past an embedded NUL is invisible to every C API downstream.
    CHECK(safe_filename(std::string("safe.txt\0/etc/passwd", 20)) == "safe.txt");
    // Control characters go, ordinary Unicode stays.
    CHECK(safe_filename("a\x01\x02z.bin") == "az.bin");
    CHECK(safe_filename("na\xC3\xAFve.bin") == "na\xC3\xAFve.bin");
    // Over-long names are truncated but keep their extension, because the
    // extension is what decides how the file opens.
    const std::string longname = std::string(400, 'a') + ".tar.gz";
    const std::string cut = safe_filename(longname);
    CHECK(cut.size() <= 255);
    CHECK(cut.ends_with(".gz"));
    // A caller-supplied fallback is honoured.
    CHECK(safe_filename("..", "unnamed") == "unnamed");

    // --- Content-Range ------------------------------------------------------
    int64_t f = 0, l = 0, t = 0;
    CHECK(parse_content_range("bytes 0-0/4096", f, l, t));
    CHECK(f == 0 && l == 0 && t == 4096);
    CHECK(parse_content_range("bytes 100-199/1234", f, l, t));
    CHECK(f == 100 && l == 199 && t == 1234);
    // "*" for the total is legal and unusable for planning; it must report
    // unknown rather than a number.
    CHECK(parse_content_range("bytes 0-99/*", f, l, t));
    CHECK(t == -1);
    // Forms this code does not understand must be refused, not guessed at --
    // guessing at a Content-Range is guessing at where bytes belong.
    CHECK(!parse_content_range("bytes */1234", f, l, t));
    CHECK(!parse_content_range("items 0-1/2", f, l, t));
    CHECK(!parse_content_range("bytes 200-100/1234", f, l, t));
    CHECK(!parse_content_range("garbage", f, l, t));

    CHECK(percent_decode("a%20b") == "a b");
    CHECK(percent_decode("100%") == "100%");        // a lone % is legal in a name
    CHECK(percent_decode("%zz") == "%zz");          // invalid escape left alone
}

// ---------------------------------------------------------------------------
// segments -- the invariant the whole engine rests on
// ---------------------------------------------------------------------------
static void area_segments() {
    using namespace siphon::segment;

    // --- a fresh map is one segment covering everything ---------------------
    {
        SegmentMap m(1000);
        CHECK(m.segment_count() == 1);
        CHECK(m.downloaded() == 0);
        CHECK(!m.complete());
        CHECK(m.check_invariants().empty());

        auto* first = m.first();
        CHECK(first->start == 0);
        CHECK(m.remaining_of(first) == 1000);
    }

    // --- splitting -----------------------------------------------------------
    {
        SegmentMap m(1000);
        auto* a = m.first();
        auto* b = m.steal(1);
        CHECK(b != nullptr);
        CHECK(m.segment_count() == 2);
        // The donor keeps the lower half and never learns it was cut.
        CHECK(m.remaining_of(a) == 500);
        CHECK(b->start == 500);
        CHECK(m.remaining_of(b) == 500);
        CHECK(m.check_invariants().empty());

        // Splitting again takes from whichever has the most left, and both are
        // equal here, so the result must still be sound whichever it picks.
        auto* c = m.steal(1);
        CHECK(c != nullptr);
        CHECK(m.segment_count() == 3);
        CHECK(m.check_invariants().empty());
    }

    // --- a split respects the minimum ---------------------------------------
    // Below 2*min_split a new connection costs more in DNS, TCP and TLS than
    // the bytes it would carry.
    {
        SegmentMap m(1000);
        // 600 would leave two 500-byte halves, both under the minimum.
        CHECK(m.steal(600) == nullptr);
        CHECK(m.segment_count() == 1);
    }
    {
        // Exactly at the boundary is allowed: two 500-byte halves are each
        // exactly the minimum, and refusing here would make min_split mean
        // "twice min_split", which is not what the name says.
        SegmentMap m(1000);
        CHECK(m.steal(500) != nullptr);
        CHECK(m.segment_count() == 2);
        // Now nothing has 1000 left, so a second split at the same minimum is
        // refused rather than producing 250-byte pieces.
        CHECK(m.steal(500) == nullptr);
        CHECK(m.check_invariants().empty());
    }

    // --- an unknown length cannot be divided --------------------------------
    {
        SegmentMap m(-1);
        CHECK(m.steal(1) == nullptr);
        CHECK(m.segment_count() == 1);
        CHECK(!m.complete());   // only EOF can end an unknown-length download
    }

    // --- a donor that raced past the split point ----------------------------
    // The donor read the old end, sized a write against it and advanced. Those
    // bytes are on disk. The boundary must move up to where it actually got,
    // never leaving a segment whose cursor is past its own end.
    {
        SegmentMap m(1000);
        auto* a = m.first();
        CHECK(m.claim(a, 900).length == 900);   // as if it had already written 900
        auto* b = m.steal(1);
        CHECK(b != nullptr);
        // The split is measured from the cursor, never from the segment start,
        // so the thief cannot be handed bytes the donor already claimed.
        CHECK(b->start >= 900);
        CHECK(m.remaining_of(a) >= 0);
        CHECK(m.check_invariants().empty());
    }

    // --- completion ----------------------------------------------------------
    {
        SegmentMap m(1000);
        auto* a = m.first();
        auto* b = m.steal(1);
        while (!m.claim(a, 4096).empty()) {}
        CHECK(!m.complete());
        while (!m.claim(b, 4096).empty()) {}
        CHECK(m.complete());
        CHECK(m.downloaded() == 1000);
    }

    // --- restore ------------------------------------------------------------
    {
        std::string err;
        // Contiguous and in order: fine.
        auto ok = SegmentMap::restore(1000, {{0, 0, 100, 500}, {1, 500, 500, 1000}}, err);
        CHECK(ok != nullptr);
        CHECK(err.empty());
        CHECK(ok->downloaded() == 100);
        CHECK(ok->check_invariants().empty());

        // Out of order on disk is not corruption, only untidiness.
        auto reordered = SegmentMap::restore(1000, {{1, 500, 500, 1000}, {0, 0, 100, 500}}, err);
        CHECK(reordered != nullptr);

        // Everything below writes bytes to the wrong offsets if resumed, so it
        // must be refused rather than repaired.
        CHECK(SegmentMap::restore(1000, {{0, 0, 0, 400}, {1, 500, 500, 1000}}, err) == nullptr);
        CHECK(err.find("contiguous") != std::string::npos);      // gap
        CHECK(SegmentMap::restore(1000, {{0, 0, 0, 600}, {1, 500, 500, 1000}}, err) == nullptr);
        CHECK(SegmentMap::restore(1000, {{0, 0, 900, 500}}, err) == nullptr);  // cursor past end
        CHECK(err.find("impossible cursor") != std::string::npos);
        CHECK(SegmentMap::restore(1000, {{0, 0, 0, 900}}, err) == nullptr);    // short coverage
        CHECK(SegmentMap::restore(1000, {}, err) == nullptr);                  // nothing at all
    }

    // --- the real thing: many threads writing while a stealer splits ---------
    // The failure this defends against is a corrupt file that only appears when
    // one range is slow. That is not something a hand-written case finds, so
    // the interleaving is randomised and the invariant is checked continuously.
    {
        constexpr int64_t kTotal = 4 * 1024 * 1024;
        SegmentMap m(kTotal);

        // Every claim is recorded as the interval it is. Afterwards they are
        // sorted and must tile [0, kTotal) exactly -- end of one is start of the
        // next, nothing missing, nothing twice. Counting fixed-size blocks
        // instead would be wrong: claims are not block-aligned, so two adjacent
        // claims share a block and look like an overlap that is not there.
        // (That mistake was made here first, and it accused the map of a bug it
        // did not have.)
        std::mutex record_mutex;
        std::vector<std::pair<int64_t, int64_t>> claims;

        std::atomic<bool> stop{false};
        std::atomic<int> invariant_failures{0};

        // One bite of a segment. An empty claim means the segment is spent --
        // which is exactly how the real write callback discovers it was stolen
        // from, so the test drives the same discipline the engine does.
        auto bite_once = [&](Segment* seg, std::mt19937& rng) {
            const Claim c = m.claim(seg, (int64_t)(rng() % 65536) + 4096);
            if (c.empty()) return false;
            {
                std::lock_guard lk(record_mutex);
                claims.emplace_back(c.offset, c.offset + c.length);
            }
            if (rng() % 8 == 0) std::this_thread::yield();
            return true;
        };

        // Each worker owns exactly one segment at a time and steals a new one
        // when it runs dry -- precisely what run() does when a connection
        // finishes. **One owner per segment is the rule**: a worker that picked
        // up a segment another worker was still draining would claim the same
        // bytes twice, and that would be the test's fault, not the map's.
        //
        // No detached threads either: every one is joined, so the assertions
        // below run against a settled map rather than a racing one.
        // Every worker takes its starting segment *before* any of them writes
        // a byte. Without the latch a fast worker can drain the whole file
        // before the others are scheduled, no split ever happens, and the test
        // passes while proving nothing about concurrent stealing.
        constexpr int kWorkers = 6;
        std::latch ready(kWorkers);
        auto worker = [&](int index) {
            std::mt19937 rng((unsigned)index * 2654435761u + 1u);
            Segment* seg = index == 0 ? m.first() : m.steal(64 * 1024);
            ready.arrive_and_wait();
            while (seg) {
                while (bite_once(seg, rng)) {}
                seg = m.steal(64 * 1024);
            }
        };

        std::thread checker([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (!m.check_invariants().empty()) invariant_failures.fetch_add(1);
                std::this_thread::yield();
            }
        });

        std::vector<std::thread> workers;
        for (int i = 0; i < kWorkers; ++i) workers.emplace_back(worker, i);
        for (auto& w : workers) w.join();
        stop.store(true, std::memory_order_relaxed);
        checker.join();

        CHECK(invariant_failures.load() == 0);
        CHECK(m.check_invariants().empty());
        CHECK(m.complete());
        CHECK(m.downloaded() == kTotal);

        // Splitting really happened -- otherwise this proves nothing about
        // concurrent stealing. The latch guarantees at least one segment per
        // worker; more than that means steals also landed mid-drain.
        CHECK(m.segment_count() >= (size_t)kWorkers);

        std::sort(claims.begin(), claims.end());
        int64_t covered = 0;
        int gaps = 0, overlaps = 0;
        for (const auto& [from, to] : claims) {
            if (from > covered) ++gaps;
            else if (from < covered) ++overlaps;
            covered = std::max(covered, to);
        }
        CHECK(gaps == 0);
        CHECK(overlaps == 0);
        CHECK(covered == kTotal);
    }
}

// ---------------------------------------------------------------------------
// download -- the engine against a server that misbehaves
// ---------------------------------------------------------------------------
namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        path = std::filesystem::temp_directory_path() /
               ("siphon-dl-" + std::to_string(::getpid()) + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<uint8_t> read_file(const std::filesystem::path& p) {
    std::vector<uint8_t> out;
    std::ifstream in(p, std::ios::binary);
    if (!in) return out;
    in.seekg(0, std::ios::end);
    out.resize((size_t)in.tellg());
    in.seekg(0);
    in.read((char*)out.data(), (std::streamsize)out.size());
    return out;
}

// For asserting about a file's contents as text -- chiefly "this string is not
// anywhere in the state file", which is how the credential tests check the
// whole document rather than only the fields they thought to look at.
std::string read_text(const std::filesystem::path& p) {
    const auto bytes = read_file(p);
    return std::string(bytes.begin(), bytes.end());
}

}  // namespace

static void area_download() {
    using namespace siphon::test;
    using namespace siphon::task;

    const auto body = pattern_body(2 * 1024 * 1024);   // 2 MiB

    // --- one connection, start to finish ------------------------------------
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/thing.bin");
        spec.save_dir = dir.path;
        Download d(spec);

        auto probe = d.probe();
        CHECK(probe.has_value());
        if (probe) {
            CHECK(probe->total == (int64_t)body.size());
            CHECK(probe->ranges);                    // proven by a 206
            CHECK(probe->filename == "thing.bin");
            CHECK(probe->etag == "\"v1\"");
        }

        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());

        const auto got = read_file(d.output_path());
        CHECK(got.size() == body.size());
        CHECK(got == body);
        // No .part files, no merge step: the bytes went straight to their
        // final home.
        CHECK(std::filesystem::exists(d.output_path()));
        int stray = 0;
        for (const auto& e : std::filesystem::directory_iterator(dir.path))
            if (e.path() != d.output_path()) ++stray;
        CHECK(stray == 0);
    }

    // --- several connections, and the file is still byte-exact --------------
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/multi.bin");
        spec.save_dir = dir.path;
        spec.connections = 6;
        spec.min_split = 64 * 1024;
        Download d(spec);

        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);
        // It really did parallelise rather than quietly falling back to one.
        CHECK(s.ranged_request_count() >= 4);
        CHECK(d.segments()->check_invariants().empty());
    }

    // --- the liar: advertises ranges, ignores them --------------------------
    // The single most dangerous server for a parallel downloader. The probe
    // must catch it and the download must fall back to one connection and
    // still produce the right file.
    {
        Behavior b;
        b.body = body;
        b.advertise_accept_ranges = true;
        b.honor_ranges = false;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/liar.bin");
        spec.save_dir = dir.path;
        spec.connections = 8;
        Download d(spec);

        auto probe = d.probe();
        CHECK(probe.has_value());
        CHECK(probe && !probe->ranges);      // the 200 gave it away
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);
    }

    // --- a server that compresses a range response --------------------------
    // The bytes arrive and look plausible; the offsets they claim to be are
    // meaningless. Producing a corrupt file here would be the worst outcome,
    // so the download must fail loudly instead.
    {
        Behavior b;
        b.body = body;
        b.gzip_ranged_responses = true;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/gz.bin");
        spec.save_dir = dir.path;
        spec.connections = 2;
        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        const auto outcome = d.run(err);
        CHECK(outcome == Outcome::Failed);
        CHECK(err.find("Content-Encoding") != std::string::npos ||
              err.find("identity") != std::string::npos);
    }

    // --- truncation mid-body ------------------------------------------------
    // Content-Length promises more than the connection delivers. Reporting
    // success here would leave a short file the user believes is complete.
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 100 * 1024;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/short.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        // What is under test is that a short body is noticed at all, not how
        // long the engine is willing to keep trying; retrying a server that
        // truncates every response only adds a minute of backoff to the suite.
        spec.max_futile_retries = 0;
        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) != Outcome::Completed);
        CHECK(!err.empty());
    }

    // --- filename from Content-Disposition ----------------------------------
    {
        Behavior b;
        b.body = pattern_body(4096);
        b.content_disposition = "attachment; filename*=UTF-8''r%C3%A9sum%C3%A9.pdf";
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/download?id=99");
        spec.save_dir = dir.path;
        Download d(spec);
        auto probe = d.probe();
        CHECK(probe.has_value());
        CHECK(probe && probe->filename == "r\xC3\xA9sum\xC3\xA9.pdf");
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path().filename() == "r\xC3\xA9sum\xC3\xA9.pdf");
    }

    // --- a server that tries to choose a path on your disk ------------------
    {
        Behavior b;
        b.body = pattern_body(1024);
        b.content_disposition = "attachment; filename=\"../../../../tmp/pwned.sh\"";
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/evil");
        spec.save_dir = dir.path;
        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path().filename() == "pwned.sh");
        CHECK(d.output_path().parent_path() == dir.path);   // stayed put
    }

    // --- the browser's request, replayed ------------------------------------
    // The server 403s anything without credentials. This is the whole point of
    // the extension, proven without a login page.
    {
        Behavior b;
        b.body = pattern_body(64 * 1024);
        b.require_auth = true;
        TestServer s(b);
        TempDir dir;

        DownloadSpec bare;
        bare.url = s.url("/private.bin");
        bare.save_dir = dir.path;
        Download without(bare);
        CHECK(!without.probe().has_value());     // 403, as it should be

        DownloadSpec spec = bare;
        spec.context.headers = {
            "Cookie: session=deadbeef",
            "User-Agent: Mozilla/5.0 (X11; Linux x86_64)",
            "Referer: https://example.com/page",
        };
        spec.connections = 3;
        Download with(spec);
        CHECK(with.prepare().has_value());
        std::string err;
        CHECK(with.run(err) == Outcome::Completed);
        CHECK(read_file(with.output_path()) == b.body);

        // Every connection carried the context, not just the first.
        const auto reqs = s.requests();
        int carried = 0;
        for (const auto& r : reqs)
            if (r.header("cookie") == "session=deadbeef" &&
                r.header("referer") == "https://example.com/page" &&
                r.header("user-agent").starts_with("Mozilla/5.0"))
                ++carried;
        CHECK(carried >= 2);
        CHECK(carried == (int)reqs.size() - 1);   // all but the unauthenticated probe
    }

    // --- unknown length ------------------------------------------------------
    // No Content-Length means EOF delimits the body and nothing can be split.
    {
        Behavior b;
        b.body = pattern_body(200 * 1024);
        b.send_content_length = false;
        b.advertise_accept_ranges = false;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/stream.bin");
        spec.save_dir = dir.path;
        spec.connections = 4;
        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == b.body);
    }

    // --- a name that is already taken ---------------------------------------
    {
        TempDir dir;
        const auto taken = dir.path / "file.zip";
        std::ofstream(taken) << "x";
        CHECK(unique_path(taken) == dir.path / "file (1).zip");
        std::ofstream(dir.path / "file (1).zip") << "x";
        CHECK(unique_path(taken) == dir.path / "file (2).zip");
        // A name with no extension still gets a suffix rather than colliding.
        const auto noext = dir.path / "README";
        std::ofstream(noext) << "x";
        CHECK(unique_path(noext) == dir.path / "README (1)");
    }
}


// ---------------------------------------------------------------------------
// resume -- picking up where an interrupted download stopped
// ---------------------------------------------------------------------------
static void area_resume() {
    using namespace siphon::test;
    using namespace siphon::task;
    using siphon::store::Sidecar;

    const auto body = pattern_body(1024 * 1024);

    // --- the control file round-trips --------------------------------------
    {
        TempDir dir;
        const auto out = dir.path / "thing.bin";

        Sidecar s;
        s.url = "https://h/thing.bin";
        s.final_url = "https://cdn/thing.bin";
        s.total = 1000;
        s.etag = "\"abc\"";
        s.last_modified = "Wed, 21 Oct 2026 07:28:00 GMT";
        s.segments = {{0, 0, 250, 500}, {1, 500, 500, 1000}};
        CHECK(s.save(out).has_value());
        CHECK(std::filesystem::exists(Sidecar::path_for(out)));
        CHECK(Sidecar::path_for(out).string() == out.string() + ".siphon");

        auto back = Sidecar::load(out);
        CHECK(back.has_value());
        if (back) {
            CHECK(back->url == s.url);
            CHECK(back->final_url == s.final_url);
            CHECK(back->total == 1000);
            CHECK(back->etag == "\"abc\"");
            CHECK(back->segments.size() == 2);
            CHECK(back->segments[0].cursor == 250);
            CHECK(back->segments[1].end == 1000);
        }

        // The write is atomic, so no .tmp is left lying about.
        CHECK(!std::filesystem::exists(out.string() + ".siphon.tmp"));

        Sidecar::remove(out);
        CHECK(!std::filesystem::exists(Sidecar::path_for(out)));
        CHECK(!Sidecar::load(out).has_value());
    }

    // --- deciding whether the bytes on disk are still the right bytes -------
    {
        Sidecar s;
        s.total = 1000;
        s.etag = "\"abc\"";
        s.last_modified = "Wed, 21 Oct 2026 07:28:00 GMT";

        CHECK(s.mismatch_against(1000, "\"abc\"", s.last_modified).empty());
        // A different length is unambiguous.
        CHECK(!s.mismatch_against(2000, "\"abc\"", s.last_modified).empty());
        CHECK(s.mismatch_against(2000, "\"abc\"", s.last_modified).find("bytes now")
              != std::string::npos);
        // A different ETag is decisive even when the length happens to match --
        // that is the case a length check alone would wave through.
        CHECK(!s.mismatch_against(1000, "\"xyz\"", s.last_modified).empty());
        CHECK(s.mismatch_against(1000, "\"xyz\"", s.last_modified).find("ETag")
              != std::string::npos);

        // Last-Modified only gets a vote when neither side has an ETag: plenty
        // of servers regenerate it without the bytes changing, and treating
        // that as a mismatch throws away downloads that were fine.
        Sidecar no_etag;
        no_etag.total = 1000;
        no_etag.last_modified = "Wed, 21 Oct 2026 07:28:00 GMT";
        CHECK(!no_etag.mismatch_against(1000, "", "Thu, 22 Oct 2026 07:28:00 GMT").empty());
        Sidecar with_etag = s;
        CHECK(with_etag.mismatch_against(1000, "\"abc\"", "Thu, 22 Oct 2026 00:00:00 GMT")
                  .empty());

        // Nothing to check against is not the same as a match.
        Sidecar blind;
        blind.total = -1;
        CHECK(!blind.mismatch_against(-1, "", "").empty());
    }

    // --- an interrupted download really does continue -----------------------
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 200 * 1024;   // die partway through
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/big.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        // This test is about resuming across two *runs*, so the first run has to
        // actually end. Retrying within one run is covered separately.
        spec.max_futile_retries = 0;

        {
            Download first(spec);
            CHECK(first.prepare().has_value());
            CHECK(!first.resumed());
            std::string err;
            CHECK(first.run(err) != Outcome::Completed);
            // A failed download leaves both the partial file and the control
            // file -- that pair is the entire point.
            CHECK(std::filesystem::exists(first.output_path()));
            CHECK(std::filesystem::exists(Sidecar::path_for(first.output_path())));
        }

        // The server stops misbehaving; the second attempt must continue rather
        // than start over, and must land on the same path rather than creating
        // "big (1).bin".
        Behavior healthy;
        healthy.body = body;
        s.set_behavior(healthy);
        s.clear_requests();

        Download second(spec);
        CHECK(second.prepare().has_value());
        CHECK(second.resumed());
        CHECK(second.output_path() == dir.path / "big.bin");
        std::string err;
        CHECK(second.run(err) == Outcome::Completed);
        CHECK(read_file(second.output_path()) == body);
        // Finishing removes the control file: its presence is what means
        // "incomplete".
        CHECK(!std::filesystem::exists(Sidecar::path_for(second.output_path())));

        // It asked for the rest, not the whole thing. Without this the file
        // would still come out right and the resume would be a lie.
        bool asked_from_offset = false;
        for (const auto& r : s.requests()) {
            const auto range = r.header("range");
            if (range.starts_with("bytes=") && range != "bytes=0-0" &&
                !range.starts_with("bytes=0-"))
                asked_from_offset = true;
        }
        CHECK(asked_from_offset);
    }

    // --- the file changed underneath ---------------------------------------
    // Splicing two revisions together produces a corrupt file that no length
    // check catches and no user can diagnose. Starting over is the only safe
    // answer, and the stale partial has to go with the stale control file.
    {
        Behavior b;
        b.body = body;
        b.etag = "\"v1\"";
        b.drop_after_bytes = 100 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/changing.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.max_futile_retries = 0;   // the first run has to end for the second to start

        {
            Download first(spec);
            CHECK(first.prepare().has_value());
            std::string err;
            CHECK(first.run(err) != Outcome::Completed);
            CHECK(std::filesystem::exists(Sidecar::path_for(dir.path / "changing.bin")));
        }

        // A different file at the same URL: new bytes, new length, new ETag.
        Behavior changed;
        changed.body = pattern_body(700 * 1024);
        changed.etag = "\"v2\"";
        s.set_behavior(changed);

        Download second(spec);
        CHECK(second.prepare().has_value());
        CHECK(!second.resumed());          // refused to splice
        std::string err;
        CHECK(second.run(err) == Outcome::Completed);
        CHECK(read_file(second.output_path()) == changed.body);
        CHECK(read_file(second.output_path()).size() == 700 * 1024);
    }

    // --- pause and continue -------------------------------------------------
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 20;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/slow.bin");
        spec.save_dir = dir.path;
        spec.connections = 2;

        Download first(spec);
        CHECK(first.prepare().has_value());
        std::thread pauser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            first.request_pause();
        });
        std::string err;
        const auto outcome = first.run(err);
        pauser.join();
        CHECK(outcome == Outcome::Paused);
        CHECK(first.progress().downloaded > 0);
        CHECK(first.progress().downloaded < (int64_t)body.size());
        CHECK(std::filesystem::exists(Sidecar::path_for(first.output_path())));

        Behavior fast;
        fast.body = body;
        s.set_behavior(fast);

        Download second(spec);
        CHECK(second.prepare().has_value());
        CHECK(second.resumed());
        CHECK(second.run(err) == Outcome::Completed);
        CHECK(read_file(second.output_path()) == body);
    }

    // --- cancelling means the file is not wanted ---------------------------
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 20;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/unwanted.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;

        Download d(spec);
        CHECK(d.prepare().has_value());
        const auto out = d.output_path();
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            d.request_cancel();
        });
        std::string err;
        CHECK(d.run(err) == Outcome::Cancelled);
        canceller.join();

        // Neither the partial file nor its control file survives -- otherwise
        // the next attempt would silently resume something abandoned on purpose.
        CHECK(!std::filesystem::exists(out));
        CHECK(!std::filesystem::exists(Sidecar::path_for(out)));
    }
}


// ---------------------------------------------------------------------------
// retry -- surviving a connection that dies, which is the ordinary case
// ---------------------------------------------------------------------------
// The bug this area exists to keep fixed: an 8 GB download over a real CDN lost
// one segment to a 30-second timeout after 168 MB and the whole task was marked
// failed. Every byte already on disk was correct and the server was fine. A
// download manager that cannot outlast a dropped connection is a download
// manager with no reason to exist.
static void area_retry() {
    using namespace siphon::task;
    using namespace siphon::test;
    using siphon::store::Sidecar;

    // --- which faults are worth another attempt -----------------------------
    // The distinction is "would this fail identically forever". Timeouts and
    // resets say nothing about the download; a malformed URL says everything.
    CHECK(is_retryable_curl_error(CURLE_OPERATION_TIMEDOUT));   // the one that bit
    CHECK(is_retryable_curl_error(CURLE_RECV_ERROR));
    CHECK(is_retryable_curl_error(CURLE_SEND_ERROR));
    CHECK(is_retryable_curl_error(CURLE_PARTIAL_FILE));
    CHECK(is_retryable_curl_error(CURLE_COULDNT_CONNECT));
    CHECK(is_retryable_curl_error(CURLE_COULDNT_RESOLVE_HOST));
    CHECK(is_retryable_curl_error(CURLE_GOT_NOTHING));
    CHECK(is_retryable_curl_error(CURLE_HTTP2_STREAM));
    CHECK(!is_retryable_curl_error(CURLE_URL_MALFORMAT));
    CHECK(!is_retryable_curl_error(CURLE_UNSUPPORTED_PROTOCOL));
    CHECK(!is_retryable_curl_error(CURLE_PEER_FAILED_VERIFICATION));
    CHECK(!is_retryable_curl_error(CURLE_TOO_MANY_REDIRECTS));
    CHECK(!is_retryable_curl_error(CURLE_OK));

    const auto body = pattern_body(600 * 1024);

    // --- a flaky server is survived, not reported ---------------------------
    // Two connections die mid-body and the third is honest. The file must come
    // out whole and byte-correct, on one run, with no user intervention.
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 100 * 1024;
        b.drop_first_n = 2;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/flaky.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());
        CHECK(read_file(d.output_path()) == body);
        // It really did have to fight -- otherwise this passes for the wrong
        // reason the day the fault injection stops working.
        CHECK(d.retries() >= 2);
        // Finishing clears the control file even when the road there was rough.
        CHECK(!std::filesystem::exists(Sidecar::path_for(d.output_path())));
    }

    // --- the retry resumes rather than restarting ---------------------------
    // Refetching from zero after every dropped connection would "work" and would
    // turn a flaky 8 GB download into an infinite one.
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 150 * 1024;
        b.drop_first_n = 1;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/once.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);

        bool asked_from_offset = false;
        for (const auto& r : s.requests()) {
            const auto range = r.header("range");
            if (range.starts_with("bytes=") && range != "bytes=0-0" &&
                !range.starts_with("bytes=0-"))
                asked_from_offset = true;
        }
        CHECK(asked_from_offset);
    }

    // --- a server that has stopped answering still fails --------------------
    // Retrying forever is the other way to get this wrong: the download would
    // sit at 3% looking busy until the machine is rebooted. Note the fault has
    // to deliver *nothing* -- a truncated response advances the file, and an
    // advancing download is one that should keep trying.
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/dead.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.max_futile_retries = 2;      // keeps the backoff inside a test's patience

        Download d(spec);
        CHECK(d.prepare().has_value());   // the probe got through; then the lights go out

        Behavior dead = b;
        dead.hang_up_on_request = true;
        s.set_behavior(dead);

        std::string err;
        const auto started = std::chrono::steady_clock::now();
        CHECK(d.run(err) == Outcome::Failed);
        const auto took = std::chrono::steady_clock::now() - started;

        // It gave up, it says so, and it says what actually went wrong rather
        // than only that it stopped.
        CHECK(err.contains("gave up"));
        CHECK(err.contains("gained nothing"));
        CHECK(!err.ends_with("last error: "));
        CHECK(d.retries() >= 2);
        // Backed off between attempts instead of hammering: two attempts is at
        // least a second of waiting.
        CHECK(took >= std::chrono::seconds(1));
        // And the partial is still resumable afterwards, which is the whole
        // reason giving up is acceptable.
        CHECK(std::filesystem::exists(Sidecar::path_for(d.output_path())));
    }

    // --- ground gained refills the budget -----------------------------------
    // The subtle version of the original bug: a download that loses a connection
    // every few hundred kilobytes must not exhaust a fixed allowance and die at
    // 90%. More drops than the budget, all of them making progress, must finish.
    {
        Behavior b;
        b.body = body;
        b.drop_after_bytes = 50 * 1024;
        b.drop_first_n = 6;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/persistent.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.max_futile_retries = 2;   // fewer than the number of drops, on purpose

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);
        CHECK(d.retries() > spec.max_futile_retries);
    }

    // --- a stranded segment is picked up, not abandoned ---------------------
    // Found by an 8 GB download that failed at 99.9% with "connections ended
    // with bytes still missing". A segment can end up with no connection on it:
    // the tuner drops a connection that stopped paying for itself, and a resumed
    // download restores more incomplete segments than it opens connections for.
    // `steal` cannot recover either, because it only splits the *largest*
    // segment and refuses to make pieces smaller than min_split -- so near the
    // end of a download, when nothing is big enough to split, the stranded bytes
    // have no way of ever being requested again.
    //
    // Reproduced here the deterministic way: pause a download carved into many
    // segments, then resume it with one connection and a min_split larger than
    // any of them.
    {
        const auto payload = pattern_body(2 * 1024 * 1024);
        Behavior b;
        b.body = payload;
        // Slow enough that the pause below lands mid-transfer rather than after
        // it: the point is to stop with several segments part-finished.
        b.stall_ms_per_chunk = 40;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/stranded.bin");
        spec.save_dir = dir.path;
        spec.connections = 6;
        spec.min_split = 64 * 1024;   // carve it into many small segments

        {
            Download first(spec);
            CHECK(first.prepare().has_value());
            std::thread stopper([&first] {
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                first.request_pause();
            });
            std::string err;
            CHECK(first.run(err) == Outcome::Paused);
            stopper.join();
            // Several segments left part-finished is the whole premise.
            CHECK(first.segments()->snapshot().size() > 2);
        }

        Behavior quick = b;
        quick.stall_ms_per_chunk = 0;
        s.set_behavior(quick);

        // One connection, and a floor above the size of anything left: every
        // segment but the first is stranded from the moment it starts, and
        // stealing cannot rescue any of them.
        DownloadSpec again = spec;
        again.connections = 1;
        again.min_split = 1 << 20;

        Download second(again);
        CHECK(second.prepare().has_value());
        CHECK(second.resumed());
        std::string err;
        CHECK(second.run(err) == Outcome::Completed);
        CHECK(err.empty());
        // The file is whole, and byte-correct: picking a stranded segment back
        // up has to resume it from its cursor, not from its start.
        CHECK(read_file(second.output_path()) == payload);
    }

    // --- a fault that will never heal is not retried at all -----------------
    // Spending a minute of backoff on a URL that cannot parse would make a typo
    // look like a network problem.
    {
        TempDir dir;
        DownloadSpec spec;
        spec.url = "htp://not a url/file.bin";
        spec.save_dir = dir.path;
        spec.connections = 1;

        Download d(spec);
        const auto started = std::chrono::steady_clock::now();
        const auto prepared = d.prepare();
        // It fails, and it fails now: no attempt, no backoff.
        CHECK(!prepared.has_value());
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
        CHECK(d.retries() == 0);
    }
}


// ---------------------------------------------------------------------------
// media -- the yt-dlp engine: a subprocess, driven by a contract
// ---------------------------------------------------------------------------
// Everything here runs against tests/fake-ytdlp.sh rather than against yt-dlp.
// What is being tested is siphon's half of the bargain -- the arguments it
// passes, the marker lines it parses, what SIGTERM leaves behind -- and testing
// that against the real thing would mean a suite that fails when a video is
// taken down.
static const std::filesystem::path& fake_ytdlp() {
    // From the binary, not from the working directory: run-all.sh and a bare
    // ./bin/Release/siphon-tests do not agree on what the CWD is, and a test
    // that only passes from the repo root is a test that fails in CI.
    static const std::filesystem::path path = [] {
        std::error_code ec;
        const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (ec) return std::filesystem::path("tests/fake-ytdlp.sh");
        // bin/Release/siphon-tests -> ../../tests/fake-ytdlp.sh
        return exe.parent_path().parent_path().parent_path() / "tests" / "fake-ytdlp.sh";
    }();
    return path;
}

static void area_media() {
    using namespace siphon::task;

    // --- the progress-line parser -------------------------------------------
    {
        MediaProgressLine p;
        CHECK(parse_media_progress("siphon-progress\t512\t2048\tNA\t1024.5", p));
        CHECK(p.downloaded == 512);
        CHECK(p.total == 2048);
        CHECK(p.speed == 1024.5);

        // No Content-Length: the estimate is the only size anyone gets, and a
        // bar that moves beats a bar that cannot be drawn.
        CHECK(parse_media_progress("siphon-progress\t100\tNA\t4096\t50.0", p));
        CHECK(p.total == 4096);

        // Nothing known yet. -1 rather than a parse failure, because "unknown"
        // is a normal state for the first line of a fragmented download.
        CHECK(parse_media_progress("siphon-progress\t0\tNA\tNA\tNA", p));
        CHECK(p.downloaded == 0);
        CHECK(p.total == -1);
        CHECK(p.speed == -1);

        // yt-dlp prints a float where a byte count is expected often enough that
        // refusing one would lose progress on real downloads.
        CHECK(parse_media_progress("siphon-progress\t1536.0\t3072\tNA\t0", p));
        CHECK(p.downloaded == 1536);

        // Lines copied verbatim from a real yt-dlp run against these exact
        // --progress-template arguments. The stand-in cannot prove the template
        // is spelled right for the program that will actually receive it; these
        // can, and they pin the shape if a future yt-dlp changes it.
        CHECK(parse_media_progress("siphon-progress\t1024\t300000\tNA\tNA", p));
        CHECK(p.downloaded == 1024);
        CHECK(p.total == 300000);
        CHECK(p.speed == -1);
        CHECK(parse_media_progress(
            "siphon-progress\t130048\t300000\tNA\t113803640.0150219", p));
        CHECK(p.downloaded == 130048);
        CHECK(p.speed > 113803640.0 && p.speed < 113803641.0);

        // Not ours, or malformed. Neither may be mistaken for progress: yt-dlp's
        // ordinary output shares the stream.
        CHECK(!parse_media_progress("[download]  50.0% of 2.00MiB", p));
        CHECK(!parse_media_progress("siphon-progress\t512\t2048", p));
        CHECK(!parse_media_progress("siphon-progress\t512\t2048\tNA\t1\textra", p));
        CHECK(!parse_media_progress("siphon-progress\tnonsense\t2048\tNA\t1", p));
        CHECK(!parse_media_progress("", p));
    }

    // --- the command line ---------------------------------------------------
    // Built where it can be read without running anything, because every one of
    // these flags is load-bearing and a silent regression in any of them looks
    // like a media site problem.
    {
        DownloadSpec spec;
        spec.kind = TaskKind::Media;
        spec.url = "https://example.com/watch?v=abc";
        spec.save_dir = "/tmp/out";
        spec.filename = "clip";
        spec.media_format = "bv*+ba/b";
        spec.max_rate = 200000;
        spec.context.headers = {"Referer: https://example.com/", "X-Odd:  spaced"};
        spec.context.cookie_file = "/tmp/jar.txt";
        spec.media_program = "/usr/bin/yt-dlp";

        const auto cmd = media_command(spec);
        const auto& a = cmd.args;
        const auto has = [&a](std::string_view s) {
            return std::find(a.begin(), a.end(), s) != a.end();
        };
        const auto value_after = [&a](std::string_view flag) -> std::string {
            const auto it = std::find(a.begin(), a.end(), flag);
            return it == a.end() || it + 1 == a.end() ? std::string() : *(it + 1);
        };

        CHECK(cmd.program == "/usr/bin/yt-dlp");
        // One task is one file. A playlist URL would otherwise become N
        // downloads sharing one row that nobody can pause individually.
        CHECK(has("--no-playlist"));
        // Pause is SIGTERM plus this. Without it a pause is a restart.
        CHECK(has("--continue"));
        // --print implies --simulate; without this it downloads nothing at all,
        // very quickly, and reports success.
        CHECK(has("--no-simulate"));
        // Otherwise yt-dlp redraws with \r and the progress is one endless line.
        CHECK(has("--newline"));
        CHECK(value_after("--paths") == "home:/tmp/out");
        // The extension is yt-dlp's to choose -- it is the half that knows what
        // container the streams ended up in.
        CHECK(value_after("--output") == "clip.%(ext)s");
        CHECK(value_after("--format") == "bv*+ba/b");
        CHECK(value_after("--limit-rate") == "200000");
        CHECK(value_after("--cookies") == "/tmp/jar.txt");
        // "Name: value" as captured, "Name:value" as yt-dlp wants it -- it takes
        // the space literally and sends a header with a leading blank.
        CHECK(has("Referer:https://example.com/"));
        CHECK(has("X-Odd:spaced"));
        // The URL is last and behind a `--`, so a link starting with a dash
        // cannot turn into an option.
        CHECK(a.size() >= 2);
        CHECK(a[a.size() - 2] == "--");
        CHECK(a.back() == spec.url);

        // No format asked for means no --format: yt-dlp's default is a better
        // answer than anything this daemon could invent.
        DownloadSpec plain;
        plain.kind = TaskKind::Media;
        plain.url = "https://example.com/v";
        const auto bare = media_command(plain);
        CHECK(std::find(bare.args.begin(), bare.args.end(), "--format") == bare.args.end());
        CHECK(std::find(bare.args.begin(), bare.args.end(), "--output") == bare.args.end());
        CHECK(bare.program == "yt-dlp");
    }

    CHECK(std::filesystem::exists(fake_ytdlp()));

    const auto spec_for = [](const TempDir& dir, const std::string& query) {
        DownloadSpec spec;
        spec.kind = TaskKind::Media;
        spec.media_program = fake_ytdlp().string();
        spec.save_dir = dir.path;
        spec.url = "https://fake.test/watch?" + query;
        return spec;
    };

    // --- it downloads, and says what it downloaded --------------------------
    {
        TempDir dir;
        auto spec = spec_for(dir, "size=8192&chunks=4&delay=0.01&name=clip&ext=mkv");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());
        // The path comes from the after_move marker, which is the only source
        // that survives post-processing changing the extension.
        CHECK(d.output_path() == dir.path / "clip.mkv");
        CHECK(std::filesystem::exists(d.output_path()));
        CHECK(std::filesystem::file_size(d.output_path()) == 8192);
        CHECK(d.progress().downloaded == 8192);
        CHECK(d.progress().total == 8192);
        // Nothing left over.
        CHECK(!std::filesystem::exists(dir.path / "clip.mkv.part"));
    }

    // --- a refusal is reported in yt-dlp's own words ------------------------
    // "yt-dlp exited with status 1" is true and useless. The line that says
    // "Video unavailable" is the one that tells someone what to do next.
    {
        TempDir dir;
        auto spec = spec_for(dir, "fail=Video unavailable");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Failed);
        CHECK(err.contains("Video unavailable"));
        // The last ERROR:, not the first line of stderr -- the stand-in prints a
        // format warning ahead of it exactly to catch that.
        CHECK(!err.contains("WARNING"));
    }

    // --- a program that is not there is refused before it is spawned --------
    {
        TempDir dir;
        auto spec = spec_for(dir, "size=1024");
        spec.media_program = "/nonexistent/yt-dlp-that-is-not-here";

        MediaDownload d(spec);
        const auto prepared = d.prepare();
        CHECK(!prepared.has_value());
        CHECK(!prepared.error().empty());
    }

    // --- pause leaves something to resume from ------------------------------
    {
        TempDir dir;
        auto spec = spec_for(dir, "hang=1&name=slow");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());

        std::thread stopper([&d] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            d.request_pause();
        });
        std::string err;
        const auto outcome = d.run(err);
        stopper.join();

        CHECK(outcome == Outcome::Paused);
        // SIGTERM rather than SIGKILL, so the .part is closed cleanly and is
        // still there to continue from.
        CHECK(std::filesystem::exists(dir.path / "slow.mp4.part"));
    }

    // --- cancel throws the partial away -------------------------------------
    // The difference that matters: pausing keeps the bytes, cancelling means
    // the user does not want the file, and leaving a .part would make the next
    // attempt silently resume something abandoned on purpose.
    {
        TempDir dir;
        auto spec = spec_for(dir, "hang=1&name=unwanted");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());

        std::thread stopper([&d] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            d.request_cancel();
        });
        std::string err;
        const auto outcome = d.run(err);
        stopper.join();

        CHECK(outcome == Outcome::Cancelled);
        CHECK(!std::filesystem::exists(dir.path / "unwanted.mp4.part"));
        CHECK(!std::filesystem::exists(dir.path / "unwanted.mp4"));
    }

    // --- pausing and then continuing produces the whole file ----------------
    {
        TempDir dir;
        auto spec = spec_for(dir, "size=16384&chunks=16&delay=0.05&name=twice");

        {
            MediaDownload first(spec);
            CHECK(first.prepare().has_value());
            std::thread stopper([&first] {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                first.request_pause();
            });
            std::string err;
            CHECK(first.run(err) == Outcome::Paused);
            stopper.join();
        }
        const auto part = dir.path / "twice.mp4.part";
        CHECK(std::filesystem::exists(part));
        const auto got_so_far = std::filesystem::file_size(part);
        CHECK(got_so_far > 0);
        CHECK(got_so_far < 16384);

        MediaDownload second(spec);
        CHECK(second.prepare().has_value());
        std::string err;
        CHECK(second.run(err) == Outcome::Completed);
        CHECK(std::filesystem::file_size(second.output_path()) == 16384);
        CHECK(!std::filesystem::exists(part));
    }

    // --- a media file is filed by kind like any other -----------------------
    // The folder rules are the daemon's, not the HTTP engine's; a video fetched
    // by yt-dlp belongs in the same place as one fetched by a direct link.
    {
        TempDir dir;
        auto spec = spec_for(dir, "size=2048&name=lecture&ext=mp4");
        spec.sort_by_type = true;

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "Video" / "lecture.mp4");
        CHECK(std::filesystem::exists(d.output_path()));
    }

    // --- and it honours a renamed folder ------------------------------------
    {
        TempDir dir;
        auto spec = spec_for(dir, "size=2048&name=talk&ext=mp4");
        spec.sort_by_type = true;
        spec.rules.set_folder(FileCategory::Video, "Films");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "Films" / "talk.mp4");
    }

    // --- exiting 0 without naming a file is not success ---------------------
    {
        TempDir dir;
        auto spec = spec_for(dir, "nofile=1&name=ghost");

        MediaDownload d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        // The planned name stands in for the printed one, so this reports the
        // file it meant to make rather than failing over a missing marker.
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path().filename() == "ghost.mp4");
    }

    // --- the daemon sends a media task to the media engine ------------------
    // The engine tests above drive MediaDownload directly. This is the seam
    // above them: `add` with kind "media" has to reach yt-dlp rather than the
    // HTTP engine, which would fetch the page and save it as a video.
    {
        auto& manager = daemon::Manager::instance();
        TempDir dir;
        // media_program() honours this, which is the whole reason it exists --
        // otherwise this test would need yt-dlp installed and a media site up.
        ::setenv("SIPHON_YTDLP", fake_ytdlp().c_str(), 1);
        CHECK(daemon::Manager::media_available());

        json req;
        req["type"] = "add";
        req["url"] = "https://fake.test/watch?size=4096&chunks=2&delay=0.01&name=viewed";
        req["save_dir"] = dir.path.string();
        req["kind"] = "media";
        std::string error;
        const int id = manager.add(req, error);
        CHECK(id > 0);
        CHECK(error.empty());

        // The shared wait helper is declared further down the file, and a media
        // task finishing is the only thing being waited on here.
        daemon::TaskSnapshot snap;
        bool finished = false;
        for (int i = 0; i < 300 && !finished; ++i) {
            if (manager.snapshot(id, snap) && snap.state == daemon::TaskState::Completed)
                finished = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(finished);
        CHECK(manager.snapshot(id, snap));
        // Reported as a media task, so a client can draw it without a connection
        // count or a segment map that do not exist.
        CHECK(snap.kind == TaskKind::Media);
        CHECK(snap.to_json().value("kind", "") == "media");
        CHECK(std::filesystem::exists(dir.path / "viewed.mp4"));
        CHECK(manager.remove(id, error));

        // And a bad kind is refused rather than quietly treated as http: a
        // client asking for an engine that does not exist has a bug, and running
        // the wrong one would hide it behind a saved HTML page.
        json bad = req;
        bad["kind"] = "torrent";
        std::string bad_error;
        CHECK(manager.add(bad, bad_error) <= 0);
        CHECK(!bad_error.empty());

        ::unsetenv("SIPHON_YTDLP");
    }

    // --- which engine a task names ------------------------------------------
    {
        CHECK(task_kind_from_name("media") == TaskKind::Media);
        CHECK(task_kind_from_name("http") == TaskKind::Http);
        // An older client sends no kind at all, and a typo is not a third
        // engine: both land on the one that has been there since v1.
        CHECK(task_kind_from_name("") == TaskKind::Http);
        CHECK(task_kind_from_name("HTTP") == TaskKind::Http);
        CHECK(task_kind_from_name("video") == TaskKind::Http);
        CHECK(std::string(to_string(TaskKind::Media)) == "media");
        CHECK(std::string(to_string(TaskKind::Http)) == "http");
    }
}


// ---------------------------------------------------------------------------
// push -- blob: and data:, the two schemes there is no request for
// ---------------------------------------------------------------------------
static void area_push() {
    using namespace siphon::task;

    // --- base64, because JSON cannot carry bytes ----------------------------
    {
        const auto round_trip = [](const std::string& text) {
            std::vector<uint8_t> out;
            return base64_decode(siphon::base64_encode(text), out) &&
                   std::string(out.begin(), out.end()) == text;
        };
        CHECK(round_trip(""));
        CHECK(round_trip("a"));            // two padding characters
        CHECK(round_trip("ab"));           // one
        CHECK(round_trip("abc"));          // none
        CHECK(round_trip("hello world"));
        CHECK(siphon::base64_encode("abc") == "YWJj");
        CHECK(siphon::base64_encode("a") == "YQ==");
        CHECK(siphon::base64_encode("ab") == "YWI=");

        // Every byte value, because a sign-extension bug only shows above 0x7f
        // and would corrupt exactly the binary files this exists for.
        std::string all;
        for (int i = 0; i < 256; ++i) all.push_back((char)i);
        CHECK(round_trip(all));

        // Refused, not repaired. A decoder that skips what it does not
        // understand turns a corrupted frame into a shorter file, and this one
        // decides what lands on someone's disk.
        std::vector<uint8_t> out;
        CHECK(!base64_decode("YWJ", out));         // not a multiple of four
        CHECK(!base64_decode("YW J=", out));       // a space is not base64
        CHECK(!base64_decode("YQ=A", out));        // a character after padding
        CHECK(!base64_decode("=AAA", out));        // padding at the front
        CHECK(!base64_decode("YWJj!!!!", out));
    }

    // --- naming a file whose URL has no name --------------------------------
    {
        CHECK(extension_for_content_type("image/png") == "png");
        CHECK(extension_for_content_type("application/pdf") == "pdf");
        // Parameters describe the encoding, not the file.
        CHECK(extension_for_content_type("text/plain; charset=utf-8") == "txt");
        CHECK(extension_for_content_type("TEXT/HTML") == "html");
        // Not in the table, but the subtype is already a usable extension.
        CHECK(extension_for_content_type("image/heic") == "heic");
        CHECK(extension_for_content_type("font/woff2") == "woff2");
        // A subtype that would make a ridiculous extension gets none rather
        // than a guess.
        CHECK(extension_for_content_type(
                  "application/vnd.openxmlformats-officedocument.wordprocessingml.document")
                  .empty());
        CHECK(extension_for_content_type("").empty());
    }

    // The pattern is deterministic per offset, so a chunk written at the wrong
    // place is detectable at the byte that is wrong rather than only by a size.
    const auto body = siphon::test::pattern_body(300 * 1024);

    const auto feed = [](PushReceive& sink, const std::vector<uint8_t>& bytes,
                         size_t chunk) {
        return std::thread([&sink, &bytes, chunk] {
            std::string error;
            for (size_t at = 0; at < bytes.size(); at += chunk) {
                const size_t n = std::min(chunk, bytes.size() - at);
                if (!sink.push({bytes.begin() + at, bytes.begin() + at + n}, error))
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            sink.finish();
        });
    };

    // --- the ordinary case: bytes in, file out ------------------------------
    {
        TempDir dir;
        DownloadSpec spec;
        spec.kind = TaskKind::Push;
        spec.url = "blob:https://example.com/2f8a-...";
        spec.save_dir = dir.path;
        spec.filename = "export.csv";
        spec.push_size = (int64_t)body.size();

        PushReceive sink(spec);
        CHECK(sink.prepare().has_value());
        CHECK(sink.output_path() == dir.path / "export.csv");

        auto writer = feed(sink, body, 64 * 1024);
        std::string err;
        const auto outcome = sink.run(err);
        writer.join();

        CHECK(outcome == Outcome::Completed);
        CHECK(err.empty());
        CHECK(read_file(sink.output_path()) == body);
        CHECK(sink.progress().downloaded == (int64_t)body.size());
        // Nothing to resume, so nothing pretending it can be.
        CHECK(!std::filesystem::exists(
            siphon::store::Sidecar::path_for(sink.output_path())));
    }

    // --- a size that was only a claim ---------------------------------------
    // The file is preallocated against what the page said. If less arrives, the
    // rest must not stay as zeroes -- that produces a file that opens, looks
    // whole, and is not.
    {
        TempDir dir;
        DownloadSpec spec;
        spec.kind = TaskKind::Push;
        spec.save_dir = dir.path;
        spec.filename = "short.bin";
        spec.push_size = 1024 * 1024;      // claimed
        const std::vector<uint8_t> actual(body.begin(), body.begin() + 4096);

        PushReceive sink(spec);
        CHECK(sink.prepare().has_value());
        auto writer = feed(sink, actual, 1024);
        std::string err;
        CHECK(sink.run(err) == Outcome::Completed);
        writer.join();

        CHECK(std::filesystem::file_size(sink.output_path()) == 4096);
        CHECK(read_file(sink.output_path()) == actual);
    }

    // --- a size nobody knew -------------------------------------------------
    {
        TempDir dir;
        DownloadSpec spec;
        spec.kind = TaskKind::Push;
        spec.save_dir = dir.path;
        spec.content_type = "image/png";
        // No filename and no size: a blob whose page said nothing about either.
        PushReceive sink(spec);
        CHECK(sink.prepare().has_value());
        // Named from the content type, because the alternative is a UUID that
        // looks like it means something.
        CHECK(sink.output_path().filename() == "download.png");

        auto writer = feed(sink, body, 100 * 1024);
        std::string err;
        CHECK(sink.run(err) == Outcome::Completed);
        writer.join();
        CHECK(read_file(sink.output_path()) == body);
    }

    // --- cancelling throws the partial away ---------------------------------
    {
        TempDir dir;
        DownloadSpec spec;
        spec.kind = TaskKind::Push;
        spec.save_dir = dir.path;
        spec.filename = "abandoned.bin";
        spec.push_size = (int64_t)body.size();

        PushReceive sink(spec);
        CHECK(sink.prepare().has_value());
        const auto path = sink.output_path();

        std::thread stopper([&sink, &body] {
            std::string error;
            sink.push({body.begin(), body.begin() + 4096}, error);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            sink.request_cancel();
        });
        std::string err;
        CHECK(sink.run(err) == Outcome::Cancelled);
        stopper.join();
        // Half a file that can never be completed is worse than none: it opens.
        CHECK(!std::filesystem::exists(path));
    }

    // --- the page went away mid-stream --------------------------------------
    {
        TempDir dir;
        DownloadSpec spec;
        spec.kind = TaskKind::Push;
        spec.save_dir = dir.path;
        spec.filename = "halfway.bin";
        spec.push_size = (int64_t)body.size();

        PushReceive sink(spec);
        CHECK(sink.prepare().has_value());
        const auto path = sink.output_path();

        std::thread closer([&sink, &body] {
            std::string error;
            sink.push({body.begin(), body.begin() + 8192}, error);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            sink.abandon("the tab was closed");
        });
        std::string err;
        CHECK(sink.run(err) == Outcome::Failed);
        closer.join();
        CHECK(err.contains("tab was closed"));
        CHECK(!std::filesystem::exists(path));

        // And it stops taking bytes, rather than dropping them silently.
        std::string late;
        CHECK(!sink.push({1, 2, 3}, late));
        CHECK(!late.empty());
    }

    // --- through the daemon, as a client would drive it ---------------------
    {
        auto& manager = daemon::Manager::instance();
        TempDir dir;

        json add;
        add["type"] = "add";
        add["url"] = "blob:https://example.com/a-uuid";
        add["save_dir"] = dir.path.string();
        add["kind"] = "push";
        add["filename"] = "report.pdf";
        add["size"] = (int64_t)body.size();
        add["content_type"] = "application/pdf";
        std::string error;
        const int id = manager.add(add, error);
        CHECK(id > 0);
        CHECK(error.empty());

        // A push task starts at once rather than queueing: max_active shares
        // bandwidth, and this uses none. Nothing here waits for a slot.
        daemon::TaskSnapshot snap;
        bool running = false;
        for (int i = 0; i < 100 && !running; ++i) {
            if (manager.snapshot(id, snap) &&
                (snap.state == daemon::TaskState::Downloading ||
                 snap.state == daemon::TaskState::Probing))
                running = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(running);

        for (size_t at = 0; at < body.size(); at += 64 * 1024) {
            const size_t n = std::min<size_t>(64 * 1024, body.size() - at);
            const bool last = at + n >= body.size();
            std::string push_error;
            CHECK(manager.push_bytes(
                id, {body.begin() + at, body.begin() + at + n}, last, push_error));
        }

        bool done = false;
        for (int i = 0; i < 200 && !done; ++i) {
            if (manager.snapshot(id, snap) && snap.state == daemon::TaskState::Completed)
                done = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(done);
        CHECK(snap.kind == TaskKind::Push);
        CHECK(snap.to_json().value("kind", "") == "push");
        CHECK(read_file(dir.path / "report.pdf") == body);

        // Pushing at a task that has finished is an error, not a no-op: the
        // client has lost track of something and dropping its bytes hides it.
        // (The task is complete by now, so the pause check below uses a fresh
        // one -- see the block after this.)
        std::string late;
        CHECK(!manager.push_bytes(id, {1, 2, 3}, false, late));
        CHECK(!late.empty());
        CHECK(!manager.push_bytes(999999, {1}, false, late));

        CHECK(manager.remove(id, error));
    }

    // --- a push cannot be paused --------------------------------------------
    // Refused rather than obeyed: stopping one discards it, because there is no
    // request to make again, and "paused" would name a state it can never leave.
    {
        auto& manager = daemon::Manager::instance();
        TempDir dir;
        json add;
        add["type"] = "add";
        add["url"] = "blob:https://example.com/slow";
        add["save_dir"] = dir.path.string();
        add["kind"] = "push";
        add["filename"] = "unpausable.bin";
        std::string error;
        const int id = manager.add(add, error);
        CHECK(id > 0);

        daemon::TaskSnapshot snap;
        bool running = false;
        for (int i = 0; i < 100 && !running; ++i) {
            if (manager.snapshot(id, snap) && snap.state == daemon::TaskState::Downloading)
                running = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(running);

        std::string why;
        CHECK(!manager.pause(id, why));
        CHECK(why.contains("cannot be paused"));
        // And the bytes already sent are still wanted -- refusing the pause must
        // not have stopped anything.
        std::string push_error;
        CHECK(manager.push_bytes(id, {1, 2, 3}, true, push_error));

        for (int i = 0; i < 200; ++i) {
            if (manager.snapshot(id, snap) &&
                snap.state != daemon::TaskState::Downloading &&
                snap.state != daemon::TaskState::Probing)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(snap.state == daemon::TaskState::Completed);
        manager.remove(id, error);
    }

    // --- pushing at a download that fetches its own bytes -------------------
    {
        auto& manager = daemon::Manager::instance();
        TempDir dir;
        json add;
        add["type"] = "add";
        add["url"] = "https://example.invalid/file.bin";
        add["save_dir"] = dir.path.string();
        std::string error;
        const int id = manager.add(add, error);
        CHECK(id > 0);

        std::string why;
        CHECK(!manager.push_bytes(id, {1, 2, 3}, false, why));
        CHECK(why.contains("fetches its own bytes"));

        manager.cancel(id, error);
    }

    // --- the wire form ------------------------------------------------------
    {
        TempDir dir;
        json add;
        add["type"] = "add";
        add["id"] = 1;
        add["url"] = "data:text/plain;base64,...";
        add["save_dir"] = dir.path.string();
        add["kind"] = "push";
        add["filename"] = "note.txt";
        const json added = daemon::dispatch(add);
        CHECK(added["ok"] == true);
        const int id = added.value("task", -1);
        CHECK(id > 0);

        // A push whose URL is one siphond could have fetched is a client
        // claiming it will hand over a file it never needed to.
        json fetchable = add;
        fetchable["url"] = "https://example.com/file.bin";
        CHECK(daemon::dispatch(fetchable)["ok"] == false);

        // base64 in, and the reply says how much was taken -- a client that
        // waits for it cannot outrun the daemon, which is the only flow control
        // this protocol has.
        json chunk;
        chunk["type"] = "push";
        chunk["id"] = 2;
        chunk["task"] = id;
        chunk["data"] = siphon::base64_encode("hello, blob");
        chunk["final"] = true;
        const json pushed = daemon::dispatch(chunk);
        CHECK(pushed["ok"] == true);
        CHECK(pushed["accepted"] == 11);

        // What it refuses.
        json bad_b64 = chunk;
        bad_b64["data"] = "not!base64";
        bad_b64["final"] = false;
        CHECK(daemon::dispatch(bad_b64)["ok"] == false);

        json no_task;
        no_task["type"] = "push";
        no_task["id"] = 3;
        no_task["data"] = siphon::base64_encode("x");
        CHECK(daemon::dispatch(no_task)["ok"] == false);

        json empty;
        empty["type"] = "push";
        empty["id"] = 4;
        empty["task"] = id;
        CHECK(daemon::dispatch(empty)["ok"] == false);

        auto& manager = daemon::Manager::instance();
        daemon::TaskSnapshot snap;
        bool done = false;
        for (int i = 0; i < 200 && !done; ++i) {
            if (manager.snapshot(id, snap) && snap.state == daemon::TaskState::Completed)
                done = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(done);
        CHECK(read_text(dir.path / "note.txt") == "hello, blob");
        std::string error;
        CHECK(manager.remove(id, error));
    }
}


// ---------------------------------------------------------------------------
// mirrors -- more than one source, and proof it was the right file
// ---------------------------------------------------------------------------
static void area_mirrors() {
    using namespace siphon::task;
    using namespace siphon::test;
    using siphon::hash::sha256_hex;

    // --- SHA-256 against the published vectors ------------------------------
    // Written out rather than linked, so it is checked against FIPS 180-4's own
    // examples rather than against itself.
    {
        CHECK(sha256_hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        CHECK(sha256_hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

        // A million 'a', which is the vector that catches a length counter that
        // overflows or a buffer boundary that is off by one.
        siphon::hash::Sha256 h;
        const std::string block(1000, 'a');
        for (int i = 0; i < 1000; ++i) h.update(block.data(), block.size());
        CHECK(h.hex() ==
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

        // Fed one byte at a time, it must agree with itself: that exercises the
        // 64-byte buffering path that the bulk calls above skip entirely.
        siphon::hash::Sha256 slow;
        const std::string text = "the quick brown fox jumps over the lazy dog, twice";
        for (char c : text) slow.update(&c, 1);
        CHECK(slow.hex() == sha256_hex(text));
    }

    // --- hashing a file -----------------------------------------------------
    {
        TempDir dir;
        const auto path = dir.path / "hashed.bin";
        {
            std::ofstream out(path, std::ios::binary);
            out << "abc";
        }
        const auto got = siphon::hash::sha256_file(path);
        CHECK(got.has_value());
        CHECK(*got == sha256_hex("abc"));
        CHECK(!siphon::hash::sha256_file(dir.path / "absent.bin").has_value());

        // Bigger than the read buffer, so the streaming path is the one under
        // test rather than a single fread.
        const auto big_path = dir.path / "big.bin";
        const auto big = pattern_body(3 * 1024 * 1024 + 7);
        {
            std::ofstream out(big_path, std::ios::binary);
            out.write((const char*)big.data(), (std::streamsize)big.size());
        }
        const auto big_hash = siphon::hash::sha256_file(big_path);
        CHECK(big_hash.has_value());
        CHECK(*big_hash == sha256_hex(std::string_view((const char*)big.data(), big.size())));
    }

    // --- comparing digests --------------------------------------------------
    {
        using siphon::hash::digest_matches;
        CHECK(digest_matches("ABC123", "abc123"));
        CHECK(digest_matches("  abc123  ", "abc123"));
        CHECK(!digest_matches("abc123", "abc124"));
        CHECK(!digest_matches("abc", "abc123"));
        // Empty matches nothing, including itself: "no digest" must never read
        // as "the digest was correct".
        CHECK(!digest_matches("", ""));
    }

    // --- Metalink 4, the standard form --------------------------------------
    {
        const std::string doc = R"(<?xml version="1.0" encoding="UTF-8"?>
<metalink xmlns="urn:ietf:params:xml:ns:metalink">
  <file name="distro.iso">
    <size>734003200</size>
    <hash type="md5">0123456789abcdef0123456789abcdef</hash>
    <hash type="sha-256">A0B1C2D3E4F5061728394a5b6c7d8e9f00112233445566778899aabbccddeeff</hash>
    <url priority="5" location="de">https://slow.example.com/distro.iso</url>
    <url priority="1" location="gb">https://fast.example.com/distro.iso</url>
    <url priority="2">ftp://ancient.example.com/distro.iso</url>
  </file>
</metalink>)";
        siphon::MetalinkFile file;
        std::string error;
        CHECK(siphon::parse_metalink(doc, file, error));
        CHECK(file.name == "distro.iso");
        CHECK(file.size == 734003200);
        // Lowercased, and the SHA-256 rather than the MD5 sitting next to it --
        // a digest that can be forged is worse than none, because it reports
        // the file as verified.
        CHECK(file.sha256 ==
              "a0b1c2d3e4f5061728394a5b6c7d8e9f00112233445566778899aabbccddeeff");
        // ftp:// is dropped: this is a list of places to fetch from, and that is
        // not one of them.
        CHECK(file.urls.size() == 2);
        // Priority order, best first.
        CHECK(file.urls[0].url == "https://fast.example.com/distro.iso");
        CHECK(file.urls[0].priority == 1);
        CHECK(file.urls[0].location == "gb");
        CHECK(file.urls[1].url == "https://slow.example.com/distro.iso");
    }

    // --- Metalink 3, which is what most mirror lists still are --------------
    {
        const std::string doc = R"(<?xml version="1.0"?>
<metalink version="3.0" xmlns="http://www.metalinker.org/">
  <files>
    <file name="thing.tar.gz">
      <verification>
        <hash type="sha256">1111111111111111111111111111111111111111111111111111111111111111</hash>
      </verification>
      <resources>
        <url type="http" preference="50">http://b.example.com/thing.tar.gz</url>
        <url type="http" preference="90">http://a.example.com/thing.tar.gz</url>
      </resources>
    </file>
  </files>
</metalink>)";
        siphon::MetalinkFile file;
        std::string error;
        CHECK(siphon::parse_metalink(doc, file, error));
        CHECK(file.name == "thing.tar.gz");
        // `sha256` without the dash, which is how version 3 spelled it.
        CHECK(file.sha256.size() == 64);
        CHECK(file.urls.size() == 2);
        // preference runs the other way round from priority: 90 beats 50.
        CHECK(file.urls[0].url == "http://a.example.com/thing.tar.gz");
    }

    // --- what the parser refuses --------------------------------------------
    {
        siphon::MetalinkFile file;
        std::string error;
        CHECK(!siphon::parse_metalink("<html><body>not a metalink</body></html>",
                                      file, error));
        CHECK(!error.empty());
        // A Metalink with nothing fetchable in it is a failure, and the message
        // says so rather than producing a download with no sources.
        CHECK(!siphon::parse_metalink(
            R"(<metalink xmlns="urn:ietf:params:xml:ns:metalink"><file name="x">
               <hash type="md5">00112233445566778899aabbccddeeff</hash>
               <url>ftp://nope.example.com/x</url></file></metalink>)",
            file, error));
        CHECK(error.contains("md5"));

        // Comments and CDATA must not end a tag early or swallow one.
        siphon::MetalinkFile ok;
        CHECK(siphon::parse_metalink(
            R"(<metalink xmlns="urn:ietf:params:xml:ns:metalink">
               <!-- a comment with <url>https://evil.example.com/x</url> in it -->
               <file name="real.bin"><url>https://good.example.com/real.bin</url>
               </file></metalink>)",
            ok, error));
        CHECK(ok.urls.size() == 1);
        CHECK(ok.urls[0].url == "https://good.example.com/real.bin");

        // Entities in a URL, which is how a query string with two parameters is
        // spelled in XML.
        siphon::MetalinkFile escaped;
        CHECK(siphon::parse_metalink(
            R"(<metalink xmlns="urn:ietf:params:xml:ns:metalink"><file name="q">
               <url>https://e.example.com/f?a=1&amp;b=2</url></file></metalink>)",
            escaped, error));
        CHECK(escaped.urls[0].url == "https://e.example.com/f?a=1&b=2");
    }

    // --- mirrors a plain HTTP response advertises ---------------------------
    {
        const std::string headers =
            "HTTP/1.1 206 Partial Content\r\n"
            "Link: <https://two.example.com/f>; rel=duplicate; pri=2\r\n"
            "Link: <https://one.example.com/f>; rel=duplicate; pri=1\r\n"
            "Link: <https://meta.example.com/f.meta4>; rel=describedby; "
            "type=\"application/metalink4+xml\"\r\n"
            "Content-Length: 1\r\n\r\n";
        const auto found = siphon::mirrors_from_link_headers(headers);
        // describedby points at the document *about* the file, not at another
        // copy of it; taking it would download XML into the middle of an ISO.
        CHECK(found.size() == 2);
        CHECK(found[0].url == "https://one.example.com/f");
        CHECK(found[1].url == "https://two.example.com/f");

        // Several in one header, which is legal and common.
        const auto multi = siphon::mirrors_from_link_headers(
            "Link: <https://a.example.com/f>; rel=duplicate, "
            "<https://b.example.com/f>; rel=duplicate\r\n");
        CHECK(multi.size() == 2);

        CHECK(siphon::mirrors_from_link_headers("Content-Type: text/plain\r\n").empty());
    }

    // --- a digest a plain HTTP response advertises --------------------------
    {
        const std::string sha = sha256_hex("abc");
        std::vector<uint8_t> raw;
        for (size_t i = 0; i < sha.size(); i += 2)
            raw.push_back((uint8_t)std::stoul(sha.substr(i, 2), nullptr, 16));
        const auto encoded = siphon::base64_encode(raw.data(), raw.size());

        CHECK(siphon::sha256_from_digest_header("Digest: sha-256=" + encoded + "\r\n")
              == sha);
        // RFC 9530's colon-wrapped form.
        CHECK(siphon::sha256_from_digest_header(
                  "Repr-Digest: sha-256=:" + encoded + ":\r\n") == sha);
        // md5 is not checked, so it is not reported as something that was.
        CHECK(siphon::sha256_from_digest_header("Digest: md5=abcd\r\n").empty());
        CHECK(siphon::sha256_from_digest_header("Content-Length: 3\r\n").empty());
    }

    CHECK(siphon::looks_like_metalink("application/metalink4+xml", "x"));
    CHECK(siphon::looks_like_metalink("application/octet-stream", "distro.meta4"));
    CHECK(siphon::looks_like_metalink("text/plain", "distro.metalink"));
    CHECK(!siphon::looks_like_metalink("application/octet-stream", "distro.iso"));

    const auto body = pattern_body(400 * 1024);
    const auto body_sha =
        sha256_hex(std::string_view((const char*)body.data(), body.size()));

    // --- two sources, one file ----------------------------------------------
    {
        Behavior b;
        b.body = body;
        b.chunk_bytes = 16 * 1024;
        TestServer one(b);
        TestServer two(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = one.url("/iso");
        spec.mirrors = {two.url("/iso")};
        spec.save_dir = dir.path;
        spec.filename = "two-sources.bin";
        spec.connections = 4;
        // Small enough that a 400 KiB file splits at all: the default floor is
        // a megabyte, and one segment means one connection means one mirror.
        spec.min_split = 32 * 1024;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);

        // Both were actually used. Without this the test passes just as well
        // with the mirror list ignored entirely, which is the regression it
        // exists to catch.
        CHECK(one.ranged_request_count() > 0);
        CHECK(two.ranged_request_count() > 0);
    }

    // --- mirrors have their own ETags ---------------------------------------
    // The trap this exists for: If-Range carries the *primary's* validator, and
    // an ETag is per-origin -- two servers with byte-identical files still have
    // different ones. Sent to a mirror it makes the mirror answer 200 with the
    // whole body, which the engine correctly treats as fatal corruption, so a
    // perfectly good mirror set would fail every time.
    {
        Behavior first;
        first.body = body;
        first.etag = "\"primary-abc\"";
        first.chunk_bytes = 16 * 1024;
        TestServer one(first);

        Behavior second = first;
        second.etag = "\"mirror-zyx\"";   // same bytes, different server
        TestServer two(second);

        TempDir dir;
        DownloadSpec spec;
        spec.url = one.url("/iso");
        spec.mirrors = {two.url("/iso")};
        spec.save_dir = dir.path;
        spec.filename = "etags.bin";
        spec.connections = 4;
        spec.min_split = 32 * 1024;
        spec.expected_sha256 = body_sha;   // what actually guards a mirror set

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());
        CHECK(read_file(d.output_path()) == body);
        CHECK(two.ranged_request_count() > 0);

        // The primary still gets its validator: dropping If-Range everywhere
        // would trade this bug for the resume-splices-two-revisions one.
        bool primary_saw_if_range = false;
        for (const auto& r : one.requests())
            if (r.has("if-range")) primary_saw_if_range = true;
        CHECK(primary_saw_if_range);

        bool mirror_saw_if_range = false;
        for (const auto& r : two.requests())
            if (r.has("if-range")) mirror_saw_if_range = true;
        CHECK(!mirror_saw_if_range);
    }

    // --- a mirror that is down is dropped, not fatal ------------------------
    {
        Behavior healthy;
        healthy.body = body;
        healthy.chunk_bytes = 16 * 1024;
        TestServer good(healthy);

        Behavior broken = healthy;
        broken.hang_up_on_request = true;
        TestServer dead(broken);

        TempDir dir;
        DownloadSpec spec;
        // The *primary* is the healthy one: the probe has to succeed for there
        // to be a download at all, and a dead primary is a different test.
        spec.url = good.url("/iso");
        spec.mirrors = {dead.url("/iso")};
        spec.save_dir = dir.path;
        spec.filename = "one-dead.bin";
        spec.connections = 4;
        // Small enough that a 400 KiB file splits at all: the default floor is
        // a megabyte, and one segment means one connection means one mirror.
        spec.min_split = 32 * 1024;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());
        CHECK(read_file(d.output_path()) == body);
        // It really did try the dead one and really did carry on.
        CHECK(dead.request_count() > 0);
        CHECK(d.retries() > 0);
    }

    // --- the digest is checked, and a good file passes ----------------------
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/verified.bin");
        spec.save_dir = dir.path;
        spec.connections = 2;
        spec.expected_sha256 = body_sha;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(err.empty());
        CHECK(std::filesystem::exists(d.output_path()));
    }

    // --- and a file that does not match is deleted --------------------------
    // The whole point of a digest. A corrupt file kept on disk is one that
    // something later will treat as genuine.
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/wrong.bin");
        spec.save_dir = dir.path;
        spec.connections = 2;
        spec.expected_sha256 = std::string(64, 'a');

        Download d(spec);
        CHECK(d.prepare().has_value());
        const auto path = d.output_path();
        std::string err;
        CHECK(d.run(err) == Outcome::Failed);
        CHECK(err.contains("SHA-256"));
        // Both digests are in the message: "it did not match" without saying
        // what it was leaves nobody able to tell a wrong hash from a bad
        // download.
        CHECK(err.contains(body_sha));
        CHECK(!std::filesystem::exists(path));
        CHECK(!std::filesystem::exists(siphon::store::Sidecar::path_for(path)));
    }

    // --- a digest the server itself published -------------------------------
    {
        Behavior b;
        b.body = body;
        b.digest_sha256_hex = body_sha;
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/self-described.bin");
        spec.save_dir = dir.path;
        spec.connections = 2;

        Download d(spec);
        CHECK(d.prepare().has_value());
        // Picked up from the probe that had to happen anyway.
        CHECK(d.probe_result().sha256 == body_sha);
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
    }

    // --- mirrors the server itself published --------------------------------
    {
        Behavior plain;
        plain.body = body;
        TestServer other(plain);

        Behavior b = plain;
        b.link_mirrors = {other.url("/iso")};
        b.link_describedby = "https://meta.example.com/iso.meta4";
        TestServer primary(b);

        TempDir dir;
        DownloadSpec spec;
        spec.url = primary.url("/iso");
        spec.save_dir = dir.path;
        spec.filename = "linked.bin";
        spec.connections = 4;
        // Small enough that a 400 KiB file splits at all: the default floor is
        // a megabyte, and one segment means one connection means one mirror.
        spec.min_split = 32 * 1024;

        Download d(spec);
        CHECK(d.prepare().has_value());
        CHECK(d.probe_result().mirrors.size() == 1);
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);
        CHECK(other.ranged_request_count() > 0);
    }

    // --- following a Metalink document --------------------------------------
    {
        Behavior real;
        real.body = body;
        TestServer file_server(real);

        const std::string doc = std::format(
            R"(<?xml version="1.0" encoding="UTF-8"?>
<metalink xmlns="urn:ietf:params:xml:ns:metalink">
  <file name="described.bin">
    <size>{}</size>
    <hash type="sha-256">{}</hash>
    <url priority="1">{}</url>
  </file>
</metalink>)",
            body.size(), body_sha, file_server.url("/described.bin"));

        Behavior meta;
        meta.body = std::vector<uint8_t>(doc.begin(), doc.end());
        meta.content_type = "application/metalink4+xml";
        TestServer meta_server(meta);

        TempDir dir;
        DownloadSpec spec;
        spec.url = meta_server.url("/described.meta4");
        spec.save_dir = dir.path;
        spec.connections = 2;
        spec.follow_metalink = true;

        Download d(spec);
        CHECK(d.prepare().has_value());
        // The name, the size and the hash all came out of the document.
        CHECK(d.output_path().filename() == "described.bin");
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == body);

        // Without asking, the document is just a file -- and saving a .meta4 is
        // a legitimate thing to want.
        TempDir plain_dir;
        DownloadSpec unfollowed = spec;
        unfollowed.save_dir = plain_dir.path;
        unfollowed.follow_metalink = false;
        Download raw(unfollowed);
        CHECK(raw.prepare().has_value());
        std::string raw_err;
        CHECK(raw.run(raw_err) == Outcome::Completed);
        CHECK(read_file(raw.output_path()).size() == doc.size());
    }

    // --- a Metalink that describes a different file -------------------------
    // Two sources filling one segment map only works if they are the same file.
    // A size that disagrees is the cheapest possible proof that they are not,
    // and it is available before a byte is written.
    {
        Behavior real;
        real.body = body;
        TestServer file_server(real);

        const std::string doc = std::format(
            R"(<metalink xmlns="urn:ietf:params:xml:ns:metalink"><file name="lying.bin">
               <size>{}</size><url>{}</url></file></metalink>)",
            body.size() + 4096, file_server.url("/lying.bin"));

        Behavior meta;
        meta.body = std::vector<uint8_t>(doc.begin(), doc.end());
        meta.content_type = "application/metalink4+xml";
        TestServer meta_server(meta);

        TempDir dir;
        DownloadSpec spec;
        spec.url = meta_server.url("/lying.meta4");
        spec.save_dir = dir.path;
        spec.follow_metalink = true;

        Download d(spec);
        const auto prepared = d.prepare();
        CHECK(!prepared.has_value());
        CHECK(prepared.error().contains("not the same file"));
    }

    // --- what the daemon accepts --------------------------------------------
    {
        TempDir dir;
        json add;
        add["type"] = "add";
        add["id"] = 1;
        add["url"] = "https://example.com/f.iso";
        add["save_dir"] = dir.path.string();
        add["mirrors"] = json::array({"https://a.example.com/f.iso"});
        add["sha256"] = std::string(64, 'A');
        add["metalink"] = false;
        // The URL is unreachable, so this only checks the request surface --
        // whether the task is accepted, not whether it downloads.
        const json ok = daemon::dispatch(add);
        CHECK(ok["ok"] == true);
        auto& manager = daemon::Manager::instance();
        std::string error;
        manager.cancel(ok.value("task", -1), error);

        // A digest that is not one is refused rather than dropped: silently
        // ignoring a typo leaves the user believing the file was checked.
        json bad_hash = add;
        bad_hash["sha256"] = "not-a-digest";
        CHECK(daemon::dispatch(bad_hash)["ok"] == false);

        // And a mirror list is held to the same scheme rule as the URL, or it
        // becomes a longer way to hand the daemon a local path.
        json bad_mirror = add;
        bad_mirror.erase("sha256");
        bad_mirror["mirrors"] = json::array({"file:///etc/passwd"});
        CHECK(daemon::dispatch(bad_mirror)["ok"] == false);

        json wrong_type = add;
        wrong_type.erase("sha256");
        wrong_type["mirrors"] = "https://a.example.com/f.iso";
        CHECK(daemon::dispatch(wrong_type)["ok"] == false);
    }
}


// ---------------------------------------------------------------------------
// tuner -- deciding how many connections to open, by measuring
// ---------------------------------------------------------------------------
static void area_tuner() {
    using namespace siphon::task;
    using Action = ConnectionTuner::Action;

    // --- host_of ------------------------------------------------------------
    CHECK(host_of("https://example.com/a/b") == "example.com");
    CHECK(host_of("http://example.com:8080/a") == "example.com");   // port is not identity
    CHECK(host_of("https://user:pw@example.com/a") == "example.com");  // nor is a credential
    CHECK(host_of("https://example.com") == "example.com");
    CHECK(host_of("https://[2001:db8::1]:80/a") == "[2001:db8::1]");
    CHECK(host_of("not a url").empty());

    // --- a link that keeps paying: the ramp keeps going ---------------------
    // The per-connection-limited CDN case, which is the whole reason a download
    // manager beats a browser.
    {
        ConnectionTuner t(1);
        double rate = 1e6;
        int connections = 1;
        int adds = 0;
        for (int i = 0; i < 40 && t.ramping(); ++i) {
            const auto a = t.tick(rate, connections);
            if (a == Action::Add) {
                ++connections;
                ++adds;
                rate *= 2.0;    // perfectly per-connection limited
            }
        }
        CHECK(adds >= 5);       // it did not stop early on a server that rewards more
        CHECK(connections >= 6);
    }

    // --- the ramp doubles, so it converges before the download ends ---------
    // Against a per-connection limit the useful count is often eight or
    // sixteen. Climbing one at a time takes longer than the transfer it is
    // tuning: this is the difference between 2.7 MiB/s and 26 MiB/s on a real
    // 1 GB download, measured.
    {
        ConnectionTuner t(1);
        int connections = 1;
        int ticks = 0;
        while (t.ramping() && ticks < 30 && connections < 16) {
            ++ticks;
            // Perfectly per-connection limited: throughput follows the count.
            t.tick(1e6 * connections, connections);
            connections = std::max(connections, t.desired());
        }
        CHECK(connections >= 16);
        // Ten ticks is twenty seconds at the real cadence. One-at-a-time would
        // need sixteen successful probes and four times as long.
        CHECK(ticks <= 10);
    }

    // --- a plateau is provisional, not a life sentence ----------------------
    // The first version set ramping=false permanently, so one noisy sample in
    // the first ten seconds fixed the connection count for a ten-minute
    // download. A plateau now settles and probes again later.
    {
        ConnectionTuner t(1);
        int connections = 1;
        // A link that gives nothing for more connections: it settles.
        for (int i = 0; i < 12 && t.ramping(); ++i) {
            t.tick(1e7, connections);
            connections = std::max(1, t.desired());
        }
        CHECK(!t.ramping());
        const int settled_at = t.desired();

        // Keep ticking at the plateau. It must eventually try again rather than
        // hold that number for the rest of the transfer.
        bool probed_again = false;
        for (int i = 0; i < 40; ++i) {
            t.tick(1e7, settled_at);
            if (t.ramping()) { probed_again = true; break; }
        }
        CHECK(probed_again);
    }

    // --- but a server that said 429 is never re-probed ----------------------
    // The re-probe above must not undo a back-off: 429 is an instruction, and
    // continuing to probe against one is how a download gets an IP banned.
    {
        ConnectionTuner t(1);
        t.throttled(8);
        for (int i = 0; i < 200; ++i) CHECK(t.tick(1e9, 7) == Action::Hold);
        CHECK(!t.ramping());
    }

    // --- a link that is already saturated: it stops --------------------------
    // Adding connections to a fast nearby origin buys nothing, and the tuner
    // must notice rather than opening connections forever.
    {
        ConnectionTuner t(1);
        double rate = 1e7;
        int connections = 1;
        for (int i = 0; i < 40 && t.ramping(); ++i) {
            const auto a = t.tick(rate, connections);
            if (a == Action::Add) ++connections;
            // rate never improves: the pipe was already full
        }
        CHECK(!t.ramping());
        CHECK(t.ceiling() >= 1);
        CHECK(connections <= 4);          // stopped quickly
        CHECK(!t.summary().empty());
    }

    // --- marginal gains below the threshold stop it too ----------------------
    {
        ConnectionTuner t(1, 0.15);
        double rate = 1e6;
        int connections = 1;
        for (int i = 0; i < 40 && t.ramping(); ++i) {
            const auto a = t.tick(rate, connections);
            if (a == Action::Add) {
                ++connections;
                rate *= 1.02;   // 2% -- real, but not worth a connection
            }
        }
        CHECK(!t.ramping());
        CHECK(connections <= 4);
    }

    // --- the server pushing back overrides everything -----------------------
    // 429 is an instruction, not a measurement: no amount of improving
    // throughput should talk the tuner back into ramping.
    {
        ConnectionTuner t(1);
        CHECK(t.ramping());
        t.throttled(8);
        CHECK(!t.ramping());
        CHECK(t.ceiling() == 7);
        CHECK(t.summary().find("pushed back") != std::string::npos);
        // Still refuses to ramp even if the rate looks wonderful now.
        CHECK(t.tick(1e9, 7) == Action::Hold);
        CHECK(t.tick(1e12, 7) == Action::Hold);
    }
    {
        // Never backs off below one connection -- zero connections is not a
        // download.
        ConnectionTuner t(1);
        t.throttled(1);
        CHECK(t.ceiling() == 1);
    }

    // --- the file itself can end the ramp ------------------------------------
    {
        ConnectionTuner t(1);
        t.cannot_split();
        CHECK(!t.ramping());
        CHECK(t.tick(1e9, 2) == Action::Hold);
        CHECK(t.summary().find("too small") != std::string::npos);
    }

    // --- a rate sampled mid-handshake must not end the ramp -----------------
    // The tuner gives a new connection a tick to get going; judging it during
    // TLS setup would stop every ramp at two.
    {
        ConnectionTuner t(1);
        CHECK(t.tick(1e6, 1) == Action::Add);
        CHECK(t.tick(0.0, 2) == Action::Hold);   // handshake: no bytes yet
        CHECK(t.ramping());
    }

    // --- what a host taught us survives to the next download ----------------
    {
        host_limits::forget_all();
        CHECK(host_limits::recall("cdn.example.com") == 0);
        host_limits::remember("cdn.example.com", 6);
        CHECK(host_limits::recall("cdn.example.com") == 6);
        CHECK(host_limits::recall("other.example.com") == 0);
        // Nonsense is not remembered.
        host_limits::remember("", 4);
        host_limits::remember("x.example.com", 0);
        CHECK(host_limits::recall("x.example.com") == 0);
        host_limits::forget_all();
        CHECK(host_limits::recall("cdn.example.com") == 0);
    }

    // --- against a real server that answers 429 ------------------------------
    {
        using namespace siphon::test;
        Behavior b;
        b.body = pattern_body(256 * 1024);
        b.fail_first_n = 1;          // the first request is refused
        b.retry_after = "0";
        TestServer s(b);
        TempDir dir;

        DownloadSpec spec;
        spec.url = s.url("/busy.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        Download d(spec);
        // The probe eats the 429 and reports it, rather than pretending the
        // server is unreachable.
        auto probe = d.probe();
        CHECK(!probe.has_value());
        CHECK(probe.error().find("429") != std::string::npos);

        // A second attempt, now that the server is done refusing, works.
        Download again(spec);
        CHECK(again.prepare().has_value());
        std::string err;
        CHECK(again.run(err) == Outcome::Completed);
        CHECK(read_file(again.output_path()) == b.body);
    }
}


// ---------------------------------------------------------------------------
// manager -- the task table that outlives every client
// ---------------------------------------------------------------------------
namespace {

// Wait for a condition rather than sleeping a fixed time: these tests drive
// real downloads on real sockets, and a fixed sleep is either flaky or slow.
template <typename Fn>
bool wait_until(Fn condition, int timeout_ms = 15000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return condition();
}

bool wait_for_state(daemon::Manager& m, int id, daemon::TaskState want,
                    int timeout_ms = 15000) {
    return wait_until([&] {
        daemon::TaskSnapshot s;
        return m.snapshot(id, s) && s.state == want;
    }, timeout_ms);
}

int add_task(daemon::Manager& m, const std::string& url,
             const std::filesystem::path& dir, int connections = 1) {
    json req;
    req["type"] = "add";
    req["url"] = url;
    req["save_dir"] = dir.string();
    req["connections"] = connections;
    std::string error;
    return m.add(req, error);
}

}  // namespace

static void area_rate() {
    using namespace siphon::task;
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::time_point{};
    const auto after = [&](double secs) {
        return t0 + std::chrono::duration_cast<clock::duration>(
                        std::chrono::duration<double>(secs));
    };

    // --- nothing is reported until a sample is worth taking -----------------
    {
        RateMeter m;
        m.start(0, t0);
        CHECK(!m.sample(1000, after(0.1)));     // too soon to mean anything
        CHECK(m.rate() == 0.0);
        CHECK(m.sample(1000, after(0.5)));      // exactly the minimum counts
        CHECK(m.rate() == 2000.0);              // seeded, not climbing from zero
    }

    // --- a steady stream converges on its real rate, not on an average of
    //     it and zero ---------------------------------------------------------
    {
        RateMeter m;
        m.start(0, t0);
        int64_t total = 0;
        for (int i = 1; i <= 40; ++i) {         // 20 seconds of 1 MiB/s
            total += 1048576 / 2;
            m.sample(total, after(i * 0.5));
        }
        CHECK(m.rate() > 1048576 * 0.99);
        CHECK(m.rate() < 1048576 * 1.01);
    }

    // --- the point of the thing: alternating samples do not alternate on
    //     screen ---------------------------------------------------------------
    // Two connections taking turns, so the raw sample swings between 0 and
    // 2 MiB/s every half second. Averaged, that is 1 MiB/s, and what a person
    // sees should stay near it rather than swinging with the samples.
    {
        RateMeter m;
        m.start(0, t0);
        int64_t total = 0;
        double lowest = 1e18, highest = 0;
        for (int i = 1; i <= 60; ++i) {
            total += (i % 2) ? 1048576 : 0;     // all of it in every other tick
            m.sample(total, after(i * 0.5));
            if (i > 20) {                       // once it has settled
                lowest = std::min(lowest, m.rate());
                highest = std::max(highest, m.rate());
            }
        }
        // The raw sample varies by a factor of infinity; the reported one by
        // well under two, and around the right number.
        CHECK(lowest > 1048576 * 0.6);
        CHECK(highest < 1048576 * 1.4);
    }

    // --- but a real change still arrives quickly ----------------------------
    // A download that stalls outright must not keep claiming a speed. One
    // smoothing constant of silence has to take most of it away.
    {
        RateMeter m;
        m.start(0, t0);
        int64_t total = 0;
        for (int i = 1; i <= 40; ++i) {
            total += 1048576 / 2;
            m.sample(total, after(i * 0.5));
        }
        const double before = m.rate();
        for (int i = 41; i <= 46; ++i) m.sample(total, after(i * 0.5));  // 3s of nothing
        CHECK(m.rate() < before * 0.4);         // ~1/e of it left, at most
        for (int i = 47; i <= 70; ++i) m.sample(total, after(i * 0.5));
        CHECK(m.rate() < before * 0.01);        // and it keeps falling to nothing
    }

    // --- a late tick counts for what it was, not for what it was scheduled to
    //     be ------------------------------------------------------------------
    // The daemon polls on a 100 ms timeout it does not always meet. A sample
    // that took six seconds must weigh like six seconds, so a long stall is not
    // under-counted into invisibility.
    {
        RateMeter slow(3.0), quick(3.0);
        slow.start(0, t0);
        quick.start(0, t0);
        slow.sample(1048576, after(1.0));       // seed both at 1 MiB/s
        quick.sample(1048576, after(1.0));

        slow.sample(1048576, after(7.0));       // one six-second sample of nothing
        for (int i = 1; i <= 12; ++i)           // the same six seconds, in halves
            quick.sample(1048576, after(1.0 + i * 0.5));

        CHECK(std::fabs(slow.rate() - quick.rate()) < 1.0);
    }

    // --- stop() means stopped ------------------------------------------------
    {
        RateMeter m;
        m.start(0, t0);
        m.sample(1048576, after(1.0));
        CHECK(m.rate() > 0);
        m.stop();
        CHECK(m.rate() == 0.0);
        // And it seeds again rather than climbing out of the zero it was left at.
        m.start(0, after(10.0));
        CHECK(m.sample(2097152, after(11.0)));
        CHECK(m.rate() == 2097152.0);
    }
}

static void area_manager() {
    using namespace siphon::test;
    auto& manager = daemon::Manager::instance();
    const auto body = pattern_body(512 * 1024);

    // --- a task runs to completion and the file is right --------------------
    {
        Behavior b;
        b.body = body;
        TestServer s(b);
        TempDir dir;

        const int id = add_task(manager, s.url("/managed.bin"), dir.path, 2);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));

        daemon::TaskSnapshot snap;
        CHECK(manager.snapshot(id, snap));
        CHECK(snap.filename == "managed.bin");
        CHECK(snap.total == (int64_t)body.size());
        CHECK(snap.downloaded == (int64_t)body.size());
        CHECK(snap.error.empty());
        CHECK(read_file(snap.path) == body);

        // The JSON a client sees carries everything it needs to draw a row.
        const json j = snap.to_json();
        CHECK(j["state"] == "completed");
        CHECK(j["id"] == id);
        CHECK(!j.contains("error"));
        // The pushed form is deliberately smaller: it goes out several times a
        // second to every subscriber and Chrome caps a frame at 1 MiB.
        const json p = snap.to_progress_json();
        CHECK(p.size() < j.size());
        CHECK(p.contains("downloaded"));
        CHECK(!p.contains("url"));
        // A finished task has no connections and no segments, and pays nothing
        // for the fields that would describe them.
        CHECK(!p.contains("connections"));
        CHECK(!p.contains("segments"));

        // But a running one carries them, because the connection count is the
        // number that moves while a download runs and the push is the only
        // thing most clients read once it has started.
        {
            daemon::TaskSnapshot live = snap;
            live.state = daemon::TaskState::Downloading;
            live.connections = 6;
            live.segments = 9;
            const json q = live.to_progress_json();
            CHECK(q["connections"] == 6);
            CHECK(q["segments"] == 9);
            // Still nothing like the full record.
            CHECK(q.size() < j.size());
            CHECK(!q.contains("url"));
            CHECK(!q.contains("path"));
        }

        std::string error;
        CHECK(manager.remove(id, error));
        CHECK(!manager.snapshot(id, snap));
    }

    // --- a failure is reported, not swallowed -------------------------------
    // A refusal rather than a dropped connection: a dropped connection is now
    // something the engine retries its way through, so using one here would be
    // testing the backoff clock instead of the manager's error reporting.
    {
        Behavior b;
        b.body = body;
        b.require_auth = true;
        TestServer s(b);
        TempDir dir;

        const int id = add_task(manager, s.url("/broken.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Failed));
        daemon::TaskSnapshot snap;
        CHECK(manager.snapshot(id, snap));
        CHECK(!snap.error.empty());
        CHECK(snap.to_json().contains("error"));

        std::string error;
        CHECK(manager.remove(id, error));
    }

    // --- pause, then resume, and the file still comes out whole -------------
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 20;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        const int id = add_task(manager, s.url("/slow.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Downloading));

        std::string error;
        CHECK(manager.pause(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Paused));

        daemon::TaskSnapshot paused;
        CHECK(manager.snapshot(id, paused));
        CHECK(paused.downloaded > 0);
        CHECK(paused.downloaded < (int64_t)body.size());

        // Let it finish quickly this time.
        Behavior fast;
        fast.body = body;
        s.set_behavior(fast);

        CHECK(manager.resume(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));
        daemon::TaskSnapshot done;
        CHECK(manager.snapshot(id, done));
        CHECK(read_file(done.path) == body);

        CHECK(manager.remove(id, error));
    }

    // --- cancel means the file is not wanted --------------------------------
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 20;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        const int id = add_task(manager, s.url("/unwanted.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Downloading));

        daemon::TaskSnapshot running;
        CHECK(manager.snapshot(id, running));
        const std::string path = running.path;

        // Removing a live task would leave a thread writing to a file nobody is
        // tracking, so it has to be refused.
        std::string error;
        CHECK(!manager.remove(id, error));
        CHECK(error.find("still running") != std::string::npos);

        CHECK(manager.cancel(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Cancelled));
        CHECK(wait_until([&] { return !std::filesystem::exists(path); }));
        CHECK(manager.remove(id, error));
    }

    // --- the queue holds the rest back --------------------------------------
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 15;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        const int was = manager.max_active();
        manager.set_max_active(1);

        std::vector<int> ids;
        for (int i = 0; i < 3; ++i)
            ids.push_back(add_task(manager, s.url("/q" + std::to_string(i) + ".bin"),
                                   dir.path, 1));

        // Exactly one runs; the others wait their turn.
        CHECK(wait_until([&] {
            int running = 0;
            for (int id : ids) {
                daemon::TaskSnapshot snap;
                if (manager.snapshot(id, snap) &&
                    (snap.state == daemon::TaskState::Downloading ||
                     snap.state == daemon::TaskState::Probing))
                    ++running;
            }
            return running == 1;
        }));

        // And the queue drains on its own as each finishes.
        Behavior fast;
        fast.body = body;
        s.set_behavior(fast);
        for (int id : ids) CHECK(wait_for_state(manager, id, daemon::TaskState::Completed, 30000));

        std::string error;
        for (int id : ids) CHECK(manager.remove(id, error));
        manager.set_max_active(was);
    }

    // --- subscribers get told -----------------------------------------------
    // The predecessor polled once a minute to draw a badge number, which is the
    // entire reason its UI felt dead. Pushes are the fix, so they get a test.
    {
        Behavior b;
        b.body = body;
        b.stall_ms_per_chunk = 10;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        std::mutex seen_mutex;
        std::vector<json> seen;
        const int token = manager.subscribe([&](const json& message) {
            std::lock_guard lk(seen_mutex);
            seen.push_back(message);
        });

        const int id = add_task(manager, s.url("/watched.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed, 30000));

        // Give the broadcaster a beat to deliver the final state change.
        wait_until([&] {
            std::lock_guard lk(seen_mutex);
            for (const auto& m : seen)
                if (m.value("type", std::string()) == "task" &&
                    m.value("state", std::string()) == "completed")
                    return true;
            return false;
        }, 3000);

        manager.unsubscribe(token);

        std::lock_guard lk(seen_mutex);
        bool saw_progress = false, saw_state = false;
        for (const auto& m : seen) {
            const auto type = m.value("type", std::string());
            if (type == "progress") {
                saw_progress = true;
                CHECK(m["tasks"].is_array());
                // A progress frame must stay far below Chrome's 1 MiB ceiling
                // no matter how busy the daemon is.
                CHECK(m.dump().size() < 64 * 1024);
            }
            if (type == "task") saw_state = true;
        }
        CHECK(saw_progress);
        CHECK(saw_state);

        // Unsubscribing really stops the pushes -- otherwise the daemon would
        // keep writing to a socket the session already closed.
        const size_t after_unsubscribe = seen.size();
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        CHECK(seen.size() == after_unsubscribe);

        std::string error;
        CHECK(manager.remove(id, error));
    }

    // --- clear takes the finished and leaves everything else alone ----------
    //
    // The distinction is the entire verb. Clearing a list is a tidying gesture,
    // and a tidying gesture that threw away a paused download's partial file --
    // or quietly stopped one that was running -- would be the most destructive
    // thing in this protocol wearing the friendliest name in it.
    {
        Behavior fast;
        fast.body = body;
        TestServer fast_server(fast);

        Behavior slow;
        slow.body = body;
        slow.stall_ms_per_chunk = 100;
        slow.chunk_bytes = 4 * 1024;
        TestServer slow_server(slow);
        TempDir dir;
        std::string error;

        const int done = add_task(manager, fast_server.url("/done.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, done, daemon::TaskState::Completed, 30000));

        const int killed = add_task(manager, slow_server.url("/killed.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, killed, daemon::TaskState::Downloading));
        CHECK(manager.cancel(killed, error));
        CHECK(wait_for_state(manager, killed, daemon::TaskState::Cancelled));

        // Paused *with bytes already written*, which is the case that matters:
        // an empty pause has nothing to lose and would pass either way.
        const int held = add_task(manager, slow_server.url("/held.bin"), dir.path, 1);
        CHECK(wait_until([&] {
            daemon::TaskSnapshot s;
            return manager.snapshot(held, s) && s.downloaded > 0;
        }));
        CHECK(manager.pause(held, error));
        CHECK(wait_for_state(manager, held, daemon::TaskState::Paused));

        const int live = add_task(manager, slow_server.url("/live.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, live, daemon::TaskState::Downloading));

        const std::vector<int> removed = manager.clear_finished();
        const auto took = [&](int id) {
            return std::find(removed.begin(), removed.end(), id) != removed.end();
        };
        // Containment, not equality: every area shares one Manager, and whatever
        // an earlier one left finished is finished too.
        CHECK(took(done));
        CHECK(took(killed));
        CHECK(!took(held));
        CHECK(!took(live));

        daemon::TaskSnapshot snap;
        CHECK(!manager.snapshot(done, snap));
        CHECK(!manager.snapshot(killed, snap));
        CHECK(manager.snapshot(held, snap));
        CHECK(snap.state == daemon::TaskState::Paused);
        CHECK(snap.downloaded > 0);
        CHECK(manager.snapshot(live, snap));
        CHECK(snap.state == daemon::TaskState::Downloading);

        // A sweep with nothing to sweep is empty, not an error: a client is
        // allowed to call this whenever it likes.
        CHECK(manager.clear_finished().empty());

        // And through the request surface, which is how every client reaches it.
        json req;
        req["type"] = "clear";
        req["id"] = 11;
        const json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == true);
        CHECK(reply["removed"].is_array());
        CHECK(reply["removed"].empty());

        CHECK(manager.cancel(live, error));
        CHECK(wait_for_state(manager, live, daemon::TaskState::Cancelled));
        manager.clear_finished();
        CHECK(manager.remove(held, error));
    }

    // --- everyone else hears about a removal --------------------------------
    //
    // The reply lists what went, but only to the client that asked. A GUI open
    // beside the browser kept drawing rows for downloads the extension had
    // already cleared, because nothing told it. Both verbs push `task-gone`.
    {
        Behavior b;
        b.body = body;
        TestServer server(b);
        TempDir dir;
        std::string error;

        std::mutex seen_mutex;
        std::vector<json> seen;
        const int token = manager.subscribe([&](const json& message) {
            if (message.value("type", std::string()) != P::msg::kTaskGone) return;
            std::lock_guard lk(seen_mutex);
            seen.push_back(message);
        });

        const auto announced = [&](int id) {
            std::lock_guard lk(seen_mutex);
            for (const auto& m : seen)
                for (const auto& v : m["ids"])
                    if (v.get<int>() == id) return true;
            return false;
        };

        // remove() -- one id.
        const int one = add_task(manager, server.url("/gone-one.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, one, daemon::TaskState::Completed, 30000));
        CHECK(manager.remove(one, error));
        CHECK(announced(one));

        // clear_finished() -- the whole sweep in a single frame, because a
        // client redraws a list and forty removals should cost it one redraw.
        const int a = add_task(manager, server.url("/gone-a.bin"), dir.path, 1);
        const int c = add_task(manager, server.url("/gone-c.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, a, daemon::TaskState::Completed, 30000));
        CHECK(wait_for_state(manager, c, daemon::TaskState::Completed, 30000));
        {
            std::lock_guard lk(seen_mutex);
            seen.clear();
        }
        const std::vector<int> swept = manager.clear_finished();
        CHECK(swept.size() >= 2);
        CHECK(announced(a));
        CHECK(announced(c));
        {
            std::lock_guard lk(seen_mutex);
            CHECK(seen.size() == 1);
            CHECK(seen.front()["ids"].size() == swept.size());
        }

        // A sweep that removed nothing says nothing: a client that redraws on
        // every frame should not redraw because somebody pressed a button that
        // did not do anything.
        {
            std::lock_guard lk(seen_mutex);
            seen.clear();
        }
        CHECK(manager.clear_finished().empty());
        {
            std::lock_guard lk(seen_mutex);
            CHECK(seen.empty());
        }

        // And a refused remove is not a removal either.
        CHECK(!manager.remove(999999, error));
        {
            std::lock_guard lk(seen_mutex);
            CHECK(seen.empty());
        }

        manager.unsubscribe(token);
    }

    // --- reveal refuses rather than guessing --------------------------------
    //
    // Nothing here opens a file manager. A unit suite that put a window on the
    // screen would be a worse offence than most of the bugs it is looking for,
    // so what is tested is every path that returns *before* the fork -- which is
    // also every path a client can provoke deliberately.
    {
        std::string error;
        CHECK(!manager.reveal(999999, error));
        CHECK(error.contains("no task"));

        // A task that never got as far as opening a file has nowhere to point.
        // Port 1 refuses immediately, so prepare() fails and `path` is still
        // empty -- the state a client sees if it clicks a row the moment it
        // appears.
        TempDir dir;
        const int stillborn = add_task(manager, "http://127.0.0.1:1/never.bin",
                                       dir.path, 1);
        CHECK(wait_for_state(manager, stillborn, daemon::TaskState::Failed));
        error.clear();
        CHECK(!manager.reveal(stillborn, error));
        CHECK(error.contains("no file yet"));

        json req;
        req["type"] = "reveal";
        req["id"] = 12;
        req["task"] = stillborn;
        const json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == false);
        CHECK(reply["error"].get<std::string>().contains("no file yet"));

        CHECK(manager.remove(stillborn, error));

        // A finished download whose file has since been moved or deleted. This
        // is the one that would otherwise open a folder and leave someone
        // hunting for a file that is not in it.
        Behavior b;
        b.body = pattern_body(4096);
        TestServer s(b);
        const int done = add_task(manager, s.url("/gone.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, done, daemon::TaskState::Completed));
        daemon::TaskSnapshot snap;
        CHECK(manager.snapshot(done, snap));
        std::error_code ec;
        std::filesystem::remove(snap.path, ec);
        error.clear();
        CHECK(!manager.reveal(done, error));
        CHECK(error.contains("not there any more"));
        CHECK(manager.remove(done, error));

        // The platform half's own refusals, which are what stop a stale row
        // opening a folder that has nothing to do with the download.
        CHECK(!plat::reveal_in_file_manager(""));
        const auto gone = plat::reveal_in_file_manager(
            dir.path / "no-such-dir" / "no-such-file.bin");
        CHECK(!gone);
        CHECK(gone.error().contains("not there any more"));
    }
}


// ---------------------------------------------------------------------------
// cookies -- the jar, and why it is a jar
// ---------------------------------------------------------------------------
static void area_cookies() {
    using namespace siphon::http;

    // --- Netscape format -----------------------------------------------------
    {
        std::vector<Cookie> cookies = {
            {"session", "abc123", ".example.com", "/", true, true, 1893456000},
            {"pref", "dark", "example.com", "/app", false, false, 0},
        };
        const std::string jar = to_netscape(cookies);

        // A leading dot is how this format spells "and subdomains", which is
        // exactly what chrome.cookies reports for a domain cookie.
        CHECK(jar.find(".example.com\tTRUE\t/\tTRUE\t1893456000\tsession\tabc123\n")
              != std::string::npos);
        CHECK(jar.find("example.com\tFALSE\t/app\tFALSE\t0\tpref\tdark\n")
              != std::string::npos);
        CHECK(jar.starts_with("# Netscape HTTP Cookie File"));

        // Nameless or domainless entries describe nothing and are dropped
        // rather than written as malformed lines.
        CHECK(to_netscape({{"", "v", "example.com"}}).find("example.com")
              == std::string::npos);
        CHECK(to_netscape({{"n", "v", ""}}).find("\tn\t") == std::string::npos);

        // A tab or newline in a value would add a field or a whole line -- that
        // is how a cookie value gets to invent a cookie for another domain.
        const std::string hostile =
            to_netscape({{"x", "a\tb\nevil.com\tTRUE\t/\tFALSE\t0\tadmin\t1",
                          "example.com"}});
        CHECK(std::count(hostile.begin(), hostile.end(), '\n') == 3);  // 2 comments + 1
        CHECK(hostile.find("evil.com\tTRUE") == std::string::npos);
    }

    // --- the file it writes --------------------------------------------------
    {
        CookieJar jar;
        CHECK(jar.empty());
        // No cookies is not an error and produces no file: a download with none
        // should not be handed an empty jar to think about.
        CHECK(jar.write({}).has_value());
        CHECK(jar.empty());

        CHECK(jar.write({{"session", "s3cret", ".example.com"}}).has_value());
        CHECK(!jar.empty());
        CHECK(std::filesystem::exists(jar.path()));

        // It holds session credentials in cleartext, so the mode is not a
        // detail. 0600, set at creation rather than after.
        const auto perms = std::filesystem::status(jar.path()).permissions();
        CHECK((perms & (std::filesystem::perms::group_all |
                        std::filesystem::perms::others_all)) ==
              std::filesystem::perms::none);

        const auto path = jar.path();
        jar.discard();
        CHECK(jar.empty());
        CHECK(!std::filesystem::exists(path));
    }

    // --- it does not outlive the download that needed it ---------------------
    {
        std::filesystem::path path;
        {
            CookieJar jar;
            CHECK(jar.write({{"a", "b", "example.com"}}).has_value());
            path = jar.path();
            CHECK(std::filesystem::exists(path));
        }
        CHECK(!std::filesystem::exists(path));
    }

    // --- a real download authenticated by the jar rather than a header -------
    // This is the case a replayed `Cookie:` header gets wrong: the link is on
    // the site and the bytes are on another host, and the header either follows
    // the redirect to somewhere it should not go or is dropped and the download
    // 403s. libcurl matching per request is what gets it right.
    {
        using namespace siphon::test;
        using namespace siphon::task;

        Behavior b;
        b.body = pattern_body(128 * 1024);
        b.require_auth = true;
        TestServer s(b);
        TempDir dir;

        CookieJar jar;
        CHECK(jar.write({{"session", "letmein", "127.0.0.1", "/", false, false, 0}})
                  .has_value());

        DownloadSpec spec;
        spec.url = s.url("/private.bin");
        spec.save_dir = dir.path;
        spec.context.cookie_file = jar.path().string();
        spec.connections = 2;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(read_file(d.output_path()) == b.body);

        // The cookie really came from the jar rather than from a header this
        // test happened to set.
        bool sent = false;
        for (const auto& r : s.requests())
            if (r.header("cookie").find("session=letmein") != std::string::npos) sent = true;
        CHECK(sent);
    }
}


// ---------------------------------------------------------------------------
// persistence -- the task list surviving a restart, and the limits
// ---------------------------------------------------------------------------
static void area_persistence() {
    using namespace siphon::test;
    auto& manager = daemon::Manager::instance();

    // --- where the state lives ----------------------------------------------
    {
        const char* saved = std::getenv("XDG_STATE_HOME");
        const std::string saved_copy = saved ? saved : "";

        ::setenv("XDG_STATE_HOME", "/tmp/xdg-state-test", 1);
        CHECK(daemon::Manager::state_path() == "/tmp/xdg-state-test/siphon/tasks.json");

        ::unsetenv("XDG_STATE_HOME");
        const auto fallback = daemon::Manager::state_path().string();
        CHECK(fallback.find(".local/state/siphon/tasks.json") != std::string::npos);
        // And the fallback lands inside the run's sandbox, not in the developer's
        // actual home. Unsetting the variable is the one move that can reach the
        // real task list, so the test that does it on purpose is the right place
        // to prove it cannot.
        CHECK(fallback.find("/siphon-tests-") != std::string::npos);

        if (!saved_copy.empty()) ::setenv("XDG_STATE_HOME", saved_copy.c_str(), 1);
    }

    // --- limits round-trip through the request surface ----------------------
    {
        const int64_t was_rate = manager.speed_limit();
        const int was_active = manager.max_active();

        json req;
        req["type"] = "limit";
        req["id"] = 1;
        req["bytes_per_sec"] = 1024 * 1024;
        req["max_active"] = 2;
        json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == true);
        CHECK(reply["bytes_per_sec"] == 1024 * 1024);
        CHECK(reply["max_active"] == 2);
        CHECK(manager.speed_limit() == 1024 * 1024);
        CHECK(manager.max_active() == 2);

        // Asking with no arguments reports rather than changes.
        json query;
        query["type"] = "limit";
        query["id"] = 2;
        reply = daemon::dispatch(query);
        CHECK(reply["bytes_per_sec"] == 1024 * 1024);
        CHECK(reply["max_active"] == 2);

        // 0 is "no limit", not "stopped".
        json clear;
        clear["type"] = "limit";
        clear["id"] = 3;
        clear["bytes_per_sec"] = 0;
        CHECK(daemon::dispatch(clear)["bytes_per_sec"] == 0);

        // Nonsense is refused rather than coerced into a number that would
        // silently throttle every download on the machine.
        json bad;
        bad["type"] = "limit";
        bad["id"] = 4;
        bad["bytes_per_sec"] = "fast";
        CHECK(daemon::dispatch(bad)["ok"] == false);
        json bad_active;
        bad_active["type"] = "limit";
        bad_active["id"] = 5;
        bad_active["max_active"] = "lots";
        CHECK(daemon::dispatch(bad_active)["ok"] == false);

        // At least one download must be able to run; 0 would wedge the queue
        // with no way to notice.
        json zero;
        zero["type"] = "limit";
        zero["id"] = 6;
        zero["max_active"] = 0;
        CHECK(daemon::dispatch(zero)["max_active"] >= 1);

        manager.set_speed_limit(was_rate);
        manager.set_max_active(was_active);
    }

    // --- a rate limit actually slows a download -----------------------------
    // Measured against the same file downloaded twice: an assertion about the
    // limit being "set" would pass with the option never reaching libcurl.
    {
        Behavior b;
        b.body = pattern_body(1024 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/limited.bin");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.max_rate = 256 * 1024;      // 1 MiB at 256 KiB/s is about 4 seconds

        Download d(spec);
        CHECK(d.prepare().has_value());
        const auto started = std::chrono::steady_clock::now();
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        const auto took = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started).count();

        CHECK(read_file(d.output_path()) == b.body);
        // Loopback would finish this in milliseconds unlimited, so anything
        // over a second proves the limit reached the socket. Deliberately not
        // asserting a tight bound -- libcurl's limiter averages over a window
        // and a strict assertion here would be a flake generator.
        CHECK(took > 1.0);
    }

    // --- state is written, and read back ------------------------------------
    {
        Behavior b;
        b.body = pattern_body(64 * 1024);
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json req;
        req["type"] = "add";
        req["url"] = s.url("/kept.bin");
        req["save_dir"] = dir.path.string();
        req["connections"] = 1;
        std::string error;
        const int id = manager.add(req, error);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));

        const auto path = daemon::Manager::state_path();
        CHECK(std::filesystem::exists(path));
        // No .tmp beside it: the write is rename-based, so a crash leaves the
        // old list rather than a truncated one.
        CHECK(!std::filesystem::exists(path.string() + ".tmp"));

        std::ifstream in(path);
        json doc;
        in >> doc;
        CHECK(doc["format"] == 1);
        CHECK(doc["tasks"].is_array());

        bool found = false;
        for (const auto& t : doc["tasks"]) {
            if (t.value("id", 0) != id) continue;
            found = true;
            CHECK(t.value("url", std::string()) == s.url("/kept.bin"));
            CHECK(t.value("state", std::string()) == "completed");
            CHECK(t.value("resolved_name", std::string()) == "kept.bin");
            // Credentials must never be here. A download manager that leaves
            // bearer tokens in ~/.local/state has turned a convenience into a
            // liability that outlives the session by months.
            CHECK(!t.contains("headers"));
            CHECK(!t.contains("cookies"));
            CHECK(!t.contains("cookie_file"));
        }
        CHECK(found);

        // And the whole file, so a credential cannot hide under a name this
        // test did not think to check.
        const std::string raw = doc.dump();
        CHECK(raw.find("Cookie") == std::string::npos);
        CHECK(raw.find("Authorization") == std::string::npos);

        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }

    // --- a task carrying credentials still keeps them out of the file -------
    {
        Behavior b;
        b.body = pattern_body(32 * 1024);
        b.require_auth = true;
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json req;
        req["type"] = "add";
        req["url"] = s.url("/private.bin");
        req["save_dir"] = dir.path.string();
        req["connections"] = 1;
        req["headers"] = json::array({"Cookie: session=topsecret",
                                      "Authorization: Bearer tok3n"});
        req["cookies"] = json::array({{{"name", "session"}, {"value", "topsecret"},
                                       {"domain", "127.0.0.1"}, {"path", "/"}}});
        std::string error;
        const int id = manager.add(req, error);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));
        CHECK(read_file((dir.path / "private.bin").string()) == b.body);

        const std::string raw = std::string(
            std::istreambuf_iterator<char>(
                *std::make_unique<std::ifstream>(daemon::Manager::state_path()).get()),
            std::istreambuf_iterator<char>());
        CHECK(!raw.empty());
        CHECK(raw.find("topsecret") == std::string::npos);
        CHECK(raw.find("tok3n") == std::string::npos);
        CHECK(raw.find("Bearer") == std::string::npos);

        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }

    // --- idle ---------------------------------------------------------------
    // What lets a socket-activated daemon exit. Getting this wrong in the
    // optimistic direction kills a running download.
    {
        Behavior b;
        b.body = pattern_body(512 * 1024);
        b.stall_ms_per_chunk = 20;
        b.chunk_bytes = 8 * 1024;
        TestServer s(b);
        TempDir dir;

        CHECK(manager.idle());   // nothing going on

        const int id = add_task(manager, s.url("/busy.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Downloading));
        CHECK(!manager.idle());  // a byte is moving: not idle

        std::string error;
        CHECK(manager.cancel(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Cancelled));
        CHECK(manager.remove(id, error));
        CHECK(manager.idle());

        // A subscriber alone keeps it alive: something is listening, and
        // exiting would drop its connection.
        const int token = manager.subscribe([](const json&) {});
        CHECK(!manager.idle());
        manager.unsubscribe(token);
        CHECK(manager.idle());
    }
}

// ---------------------------------------------------------------------------
// Filing downloads into folders by kind.
//
// The table lives in core because two things read it -- the engine that picks
// the folder and the window that draws the sidebar -- and a file listed under
// Programs but saved into Video/ would look like a bug in neither.
static void area_categories() {
    using namespace siphon::test;

    // --- the table ----------------------------------------------------------
    CHECK(category_of("ubuntu-25.10.iso") == FileCategory::Programs);
    CHECK(category_of("movie.mkv") == FileCategory::Video);
    CHECK(category_of("album.flac") == FileCategory::Music);
    CHECK(category_of("report.pdf") == FileCategory::Documents);
    CHECK(category_of("toolchain.tar.zst") == FileCategory::Compressed);

    // Case, and a path rather than a bare name.
    CHECK(category_of("HOLIDAY.MP4") == FileCategory::Video);
    CHECK(category_of("/home/x/Downloads/thing.deb") == FileCategory::Programs);

    // A dot in a directory name must not donate an extension to a file that has
    // none, and a query string must not become one.
    CHECK(category_of("/srv/files.video/README") == FileCategory::Other);
    CHECK(category_of("clip.mp4?token=abc123") == FileCategory::Video);

    CHECK(category_of("") == FileCategory::Other);
    CHECK(category_of("noextension") == FileCategory::Other);
    CHECK(category_of(".bashrc") == FileCategory::Other);   // leading dot, not an ext
    CHECK(category_of("trailing.") == FileCategory::Other);

    // Other means the base directory, not a folder called Other -- a directory
    // full of one-file folders is worse than no sorting.
    CHECK(category_dir(FileCategory::Other).empty());
    CHECK(category_dir(FileCategory::Video) == "Video");

    // The wire names round-trip, because they end up in a config file.
    for (auto c : {FileCategory::Other, FileCategory::Compressed, FileCategory::Documents,
                   FileCategory::Music, FileCategory::Programs, FileCategory::Video})
        CHECK(category_from_name(category_name(c)) == c);

    // --- the engine actually files it there ---------------------------------
    {
        Behavior b;
        b.body = pattern_body(32 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/clip.mp4");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.sort_by_type = true;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "Video" / "clip.mp4");
        CHECK(read_file(d.output_path()) == b.body);
    }

    // --- and leaves an unclassifiable one where it was going -----------------
    {
        Behavior b;
        b.body = pattern_body(8 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/mystery");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.sort_by_type = true;

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "mystery");
    }

    // --- off by default, and off means off ----------------------------------
    {
        Behavior b;
        b.body = pattern_body(8 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/clip.mp4");
        spec.save_dir = dir.path;
        spec.connections = 1;
        CHECK(spec.sort_by_type == false);

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "clip.mp4");
    }

    // --- the daemon setting reaches a task added by any client ---------------
    {
        auto& manager = daemon::Manager::instance();
        Behavior b;
        b.body = pattern_body(16 * 1024);
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json config;
        config["type"] = "config";
        config["id"] = 1;
        config["sort_by_type"] = true;
        json reply = daemon::dispatch(config);
        CHECK(reply["ok"] == true);
        CHECK(reply["sort_by_type"] == true);

        // Asking without changing anything reports.
        json query;
        query["type"] = "config";
        query["id"] = 2;
        CHECK(daemon::dispatch(query)["sort_by_type"] == true);

        // A plain add -- no sort_by_type field, exactly what the extension sends
        // -- still gets filed, which is the entire point of putting this in the
        // daemon rather than in each client.
        const int id = add_task(manager, s.url("/song.flac"), dir.path, 1);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));
        CHECK(std::filesystem::exists(dir.path / "Music" / "song.flac"));

        // And it survives a restart with the task.
        const std::string raw = read_text(daemon::Manager::state_path());
        CHECK(raw.find("\"sort_by_type\":true") != std::string::npos);

        json off;
        off["type"] = "config";
        off["id"] = 3;
        off["sort_by_type"] = false;
        CHECK(daemon::dispatch(off)["sort_by_type"] == false);

        json bad;
        bad["type"] = "config";
        bad["id"] = 4;
        bad["sort_by_type"] = "yes please";
        CHECK(daemon::dispatch(bad)["ok"] == false);

        std::string error;
        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }
}

// ---------------------------------------------------------------------------
// Disagreeing with the built-in table: renaming a category's folder, and
// filing an extension somewhere other than where the table puts it.
//
// The rules are a value type layered over that table rather than a replacement
// for it, so the tests that matter are the ones about the layering: an override
// wins, everything it does not mention still works, and nothing a client sends
// can turn a folder name into a path outside the download directory.
static void area_category_rules() {
    using namespace siphon::test;

    // --- empty rules are the built-in table ---------------------------------
    {
        CategoryRules rules;
        CHECK(rules.empty());
        CHECK(rules.category_of("movie.mkv") == FileCategory::Video);
        CHECK(rules.category_dir(FileCategory::Video) == "Video");
        CHECK(rules.category_dir(FileCategory::Other).empty());
    }

    // --- an override wins, and only for what it names ------------------------
    {
        CategoryRules rules;
        rules.set_extension("deb", FileCategory::Documents);
        rules.set_folder(FileCategory::Video, "Films");

        CHECK(rules.category_of("libc.deb") == FileCategory::Documents);
        CHECK(rules.category_of("thing.rpm") == FileCategory::Programs);
        CHECK(rules.category_dir(FileCategory::Video) == "Films");
        CHECK(rules.category_dir(FileCategory::Programs) == "Programs");
        // The overrides are what goes on the wire, not the whole table.
        CHECK(rules.extensions().size() == 1);
        CHECK(rules.folders().size() == 1);
        // And the effective view fills the rest in.
        const auto effective = rules.effective_folders();
        CHECK(effective.size() == 6);
        CHECK(effective.at(FileCategory::Video) == "Films");
        CHECK(effective.at(FileCategory::Music) == "Music");
    }

    // --- blanking a folder is a setting, not a reset ------------------------
    {
        CategoryRules rules;
        rules.set_folder(FileCategory::Documents, "");
        CHECK(rules.category_dir(FileCategory::Documents).empty());
        CHECK(!rules.empty());
        rules.clear_folder(FileCategory::Documents);
        CHECK(rules.category_dir(FileCategory::Documents) == "Documents");
        CHECK(rules.empty());
    }

    // --- and Other can be given one -----------------------------------------
    // The default is deliberately no folder, because a directory full of
    // one-file folders is worse than no sorting. That is a default, not a rule:
    // someone who wants everything swept into Misc/ is entitled to say so.
    {
        CategoryRules rules;
        rules.set_folder(FileCategory::Other, "Misc");
        CHECK(rules.category_dir(FileCategory::Other) == "Misc");
        CHECK(rules.category_of("noextension") == FileCategory::Other);
    }

    // --- a folder name is a path this daemon will create --------------------
    {
        CHECK(CategoryRules::folder_problem("Films").empty());
        CHECK(CategoryRules::folder_problem("").empty());          // base directory
        CHECK(CategoryRules::folder_problem("Media/Video").empty());
        CHECK(CategoryRules::folder_problem("my..files").empty()); // not a component
        CHECK(CategoryRules::folder_problem("Films 2024").empty());

        CHECK(!CategoryRules::folder_problem("/etc").empty());
        CHECK(!CategoryRules::folder_problem("..").empty());
        CHECK(!CategoryRules::folder_problem("../..").empty());
        CHECK(!CategoryRules::folder_problem("a/../../b").empty());
        CHECK(!CategoryRules::folder_problem(".").empty());
        CHECK(!CategoryRules::folder_problem("a//b").empty());
        CHECK(!CategoryRules::folder_problem("a/").empty());
        CHECK(!CategoryRules::folder_problem("bad\nname").empty());
        CHECK(!CategoryRules::folder_problem(std::string(300, 'x')).empty());
    }

    // --- extension keys ------------------------------------------------------
    {
        CHECK(CategoryRules::normalise_extension("deb") == "deb");
        CHECK(CategoryRules::normalise_extension(".DEB") == "deb");
        CHECK(CategoryRules::normalise_extension("TorRent") == "torrent");
        // A whole filename or a path is not an extension. Keeping the tail would
        // quietly map more than was asked for.
        CHECK(CategoryRules::normalise_extension("archive.tar.gz").empty());
        CHECK(CategoryRules::normalise_extension("a/b").empty());
        CHECK(CategoryRules::normalise_extension(".").empty());
        CHECK(CategoryRules::normalise_extension("").empty());
    }

    // --- the wire shape round-trips -----------------------------------------
    {
        CategoryRules rules;
        rules.set_folder(FileCategory::Video, "Films");
        rules.set_folder(FileCategory::Documents, "");
        rules.set_extension(".DEB", FileCategory::Documents);

        CategoryRules copy;
        std::string error;
        CHECK(copy.merge_json(rules.to_json(), error));
        CHECK(error.empty());
        CHECK(copy.category_dir(FileCategory::Video) == "Films");
        CHECK(copy.category_dir(FileCategory::Documents).empty());
        CHECK(copy.category_of("libc.deb") == FileCategory::Documents);
        CHECK(copy.to_json() == rules.to_json());
    }

    // --- null clears, "" does not -------------------------------------------
    {
        CategoryRules rules;
        std::string error;
        CHECK(rules.merge_json(json::parse(R"({"folders":{"video":"Films"}})"), error));
        CHECK(rules.category_dir(FileCategory::Video) == "Films");

        CHECK(rules.merge_json(json::parse(R"({"folders":{"video":""}})"), error));
        CHECK(rules.category_dir(FileCategory::Video).empty());
        CHECK(rules.folders().size() == 1);

        CHECK(rules.merge_json(json::parse(R"({"folders":{"video":null}})"), error));
        CHECK(rules.category_dir(FileCategory::Video) == "Video");
        CHECK(rules.folders().empty());
    }

    // --- merging leaves alone what it does not mention ----------------------
    {
        CategoryRules rules;
        std::string error;
        CHECK(rules.merge_json(json::parse(R"({"folders":{"video":"Films"}})"), error));
        CHECK(rules.merge_json(json::parse(R"({"folders":{"music":"Tunes"}})"), error));
        CHECK(rules.category_dir(FileCategory::Video) == "Films");
        CHECK(rules.category_dir(FileCategory::Music) == "Tunes");
    }

    // --- a refused request changes nothing ----------------------------------
    // Half a config is worse than none: the client is told it failed while the
    // daemon is already filing downloads under names from a rejected request.
    {
        CategoryRules rules;
        std::string error;
        CHECK(rules.merge_json(json::parse(R"({"folders":{"video":"Films"}})"), error));

        CHECK(!rules.merge_json(
            json::parse(R"({"folders":{"music":"Tunes","programs":".."}})"), error));
        CHECK(!error.empty());
        CHECK(rules.category_dir(FileCategory::Music) == "Music");
        CHECK(rules.category_dir(FileCategory::Video) == "Films");

        CHECK(!rules.merge_json(
            json::parse(R"({"extensions":{"deb":"documents","rpm":"vidoe"}})"), error));
        CHECK(rules.category_of("libc.deb") == FileCategory::Programs);

        // And the message names the word that was wrong plus the ones that work,
        // because "invalid category" sends someone to read the source.
        CHECK(error.find("vidoe") != std::string::npos);
        CHECK(error.find("compressed") != std::string::npos);
    }

    // --- shapes that are not maps at all ------------------------------------
    {
        CategoryRules rules;
        std::string error;
        CHECK(!rules.merge_json(json::parse(R"({"folders":["Films"]})"), error));
        CHECK(!rules.merge_json(json::parse(R"({"extensions":"deb"})"), error));
        CHECK(!rules.merge_json(json::parse(R"({"folders":{"video":7}})"), error));
        CHECK(!rules.merge_json(json::parse(R"({"extensions":{"":"video"}})"), error));
        CHECK(rules.empty());
        // Neither key present is not an error -- that is how a client asks
        // without changing anything.
        CHECK(rules.merge_json(json::parse(R"({"sort_by_type":true})"), error));
    }

    // --- the engine files into the renamed folder ---------------------------
    {
        Behavior b;
        b.body = pattern_body(32 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/clip.mp4");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.sort_by_type = true;
        spec.rules.set_folder(FileCategory::Video, "Films");

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "Films" / "clip.mp4");
        CHECK(read_file(d.output_path()) == b.body);
    }

    // --- a remapped extension, and a nested folder --------------------------
    {
        Behavior b;
        b.body = pattern_body(16 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/libc.deb");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.sort_by_type = true;
        spec.rules.set_extension("deb", FileCategory::Documents);
        spec.rules.set_folder(FileCategory::Documents, "Paper/Manuals");

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "Paper" / "Manuals" / "libc.deb");
    }

    // --- a blanked folder leaves that kind in the base directory ------------
    {
        Behavior b;
        b.body = pattern_body(8 * 1024);
        TestServer s(b);
        TempDir dir;

        using namespace siphon::task;
        DownloadSpec spec;
        spec.url = s.url("/notes.pdf");
        spec.save_dir = dir.path;
        spec.connections = 1;
        spec.sort_by_type = true;
        spec.rules.set_folder(FileCategory::Documents, "");

        Download d(spec);
        CHECK(d.prepare().has_value());
        std::string err;
        CHECK(d.run(err) == Outcome::Completed);
        CHECK(d.output_path() == dir.path / "notes.pdf");
    }

    // --- through the request surface, and into a real download --------------
    {
        auto& manager = daemon::Manager::instance();
        Behavior b;
        b.body = pattern_body(16 * 1024);
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json req;
        req["type"] = "config";
        req["id"] = 1;
        req["sort_by_type"] = true;
        req["folders"] = json{{"music", "Tunes"}};
        req["extensions"] = json{{"deb", "music"}};
        json reply = daemon::dispatch(req);
        CHECK(reply["ok"] == true);
        CHECK(reply["folders"]["music"] == "Tunes");
        CHECK(reply["extensions"]["deb"] == "music");
        // Overrides only: a category nobody renamed is not in the reply, because
        // the default is compiled into every client that links core.
        CHECK(!reply["folders"].contains("video"));

        // A plain add, exactly what the extension sends -- the rules are the
        // daemon's, so they apply without the client knowing they exist.
        const int id = add_task(manager, s.url("/libc.deb"), dir.path, 1);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));
        CHECK(std::filesystem::exists(dir.path / "Tunes" / "libc.deb"));

        // Persisted with the task list, so a restart keeps them.
        const std::string raw = read_text(daemon::Manager::state_path());
        CHECK(raw.find("\"Tunes\"") != std::string::npos);
        CHECK(raw.find("\"categories\"") != std::string::npos);

        // A refusal comes back as an error rather than as a partial change.
        json bad;
        bad["type"] = "config";
        bad["id"] = 2;
        bad["folders"] = json{{"video", "../escape"}};
        json refusal = daemon::dispatch(bad);
        CHECK(refusal["ok"] == false);
        CHECK(refusal["error"].get<std::string>().find("..") != std::string::npos);
        CHECK(daemon::dispatch(json{{"type", "config"}, {"id", 3}})["folders"]
                  .contains("video") == false);

        // Put it back for whatever runs next -- this manager is a singleton and
        // a leaked rule would file some other area's download into Tunes/.
        json reset;
        reset["type"] = "config";
        reset["id"] = 4;
        reset["sort_by_type"] = false;
        reset["folders"] = json{{"music", nullptr}};
        reset["extensions"] = json{{"deb", nullptr}};
        CHECK(daemon::dispatch(reset)["ok"] == true);

        std::string error;
        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }
}

// ---------------------------------------------------------------------------
// Re-supplying credentials to a task that lost them across a restart.
//
// The daemon keeps the task list and deliberately drops the session that went
// with it. That is the right call -- see area_persistence, which proves nothing
// secret reaches the disk -- but it leaves a restored authenticated download
// unable to authenticate, and only a client still holding a browser session can
// fix it. So the daemon has to say which tasks are affected and take a
// replacement context.
static void area_credentials() {
    using namespace siphon::test;
    auto& manager = daemon::Manager::instance();

    // --- a User-Agent is not a credential -----------------------------------
    // It is reconstructible at any moment, so a task carrying only one has lost
    // nothing worth telling anyone about. Flagging it would be a prompt the user
    // learns to click past, which is how a real prompt gets missed.
    {
        Behavior b;
        b.body = pattern_body(8 * 1024);
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json req;
        req["type"] = "add";
        req["url"] = s.url("/plain.bin");
        req["save_dir"] = dir.path.string();
        req["connections"] = 1;
        req["headers"] = json::array({"User-Agent: siphon-test", "Referer: http://x/"});
        std::string error;
        const int id = manager.add(req, error);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));

        std::ifstream in(daemon::Manager::state_path());
        json doc;
        in >> doc;
        bool found = false;
        for (const auto& t : doc["tasks"]) {
            if (t.value("id", 0) != id) continue;
            found = true;
            CHECK(t.value("had_credentials", true) == false);
        }
        CHECK(found);

        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }

    // --- a restored task that had one says so -------------------------------
    {
        Behavior b;
        b.body = pattern_body(2 * 1024 * 1024);
        b.stall_ms_per_chunk = 30;          // slow enough to still be running
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        json req;
        req["type"] = "add";
        req["url"] = s.url("/private.bin");
        req["save_dir"] = dir.path.string();
        req["connections"] = 1;
        req["cookies"] = json::array({{{"name", "session"}, {"value", "topsecret"},
                                       {"domain", "127.0.0.1"}, {"path", "/"}}});
        std::string error;
        const int id = manager.add(req, error);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Downloading));
        CHECK(manager.pause(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Paused));

        // The flag is on disk; the session is not.
        const std::string raw = read_text(daemon::Manager::state_path());
        CHECK(raw.find("\"had_credentials\":true") != std::string::npos);
        CHECK(raw.find("topsecret") == std::string::npos);

        // Take the task out of the live manager before restoring a copy of the
        // file into a second one -- two Managers owning the same partial file is
        // not a situation this is trying to test.
        CHECK(manager.remove(id, error));
        {
            std::ofstream out(daemon::Manager::state_path(), std::ios::trunc);
            out << raw;
        }

        // A real restart, as far as the task table is concerned.
        daemon::Manager restarted;
        daemon::TaskSnapshot restored;
        CHECK(restarted.snapshot(id, restored));
        CHECK(restored.state == daemon::TaskState::Paused);
        CHECK(restored.needs_credentials);
        // And it is visible to a client, which is the entire point.
        json listed;
        for (const auto& t : restarted.list())
            if (t.id == id) listed = t.to_json();
        CHECK(listed.value("needs_credentials", false));

        // Handing it a User-Agent does not count as fixing it.
        json weak;
        weak["headers"] = json::array({"User-Agent: siphon-test"});
        CHECK(restarted.supply_credentials(id, weak, error));
        CHECK(restarted.snapshot(id, restored) && restored.needs_credentials);

        // Handing it a session does.
        json good;
        good["cookies"] = json::array({{{"name", "session"}, {"value", "fresh"},
                                        {"domain", "127.0.0.1"}, {"path", "/"}}});
        CHECK(restarted.supply_credentials(id, good, error));
        CHECK(restarted.snapshot(id, restored) && !restored.needs_credentials);

        ::unsetenv("XDG_STATE_HOME");
    }

    // --- the replacement context actually reaches libcurl -------------------
    // The assertion that matters. Everything above is bookkeeping; this is the
    // one that fails if the new headers are stored and never sent.
    {
        Behavior b;
        b.body = pattern_body(128 * 1024);
        b.require_auth = true;
        TestServer s(b);
        TempDir dir;
        TempDir state;
        ::setenv("XDG_STATE_HOME", state.path.c_str(), 1);

        // No credentials: the server refuses it, exactly as it would refuse a
        // restored task somebody resumed without thinking.
        const int id = add_task(manager, s.url("/guarded.bin"), dir.path, 1);
        CHECK(id > 0);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Failed));

        std::string error;
        json creds;
        creds["headers"] = json::array({"Authorization: Bearer tok3n"});
        CHECK(manager.supply_credentials(id, creds, error));

        CHECK(manager.resume(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));
        CHECK(read_file((dir.path / "guarded.bin").string()) == b.body);

        // Supplying a session did not put one on disk.
        const std::string raw = read_text(daemon::Manager::state_path());
        CHECK(raw.find("tok3n") == std::string::npos);
        CHECK(raw.find("Bearer") == std::string::npos);

        // A finished task cannot be handed a new session -- there is nothing
        // left to authenticate, and accepting it would write a jar nobody reads.
        CHECK(!manager.supply_credentials(id, creds, error));
        CHECK(!error.empty());

        CHECK(manager.remove(id, error));
        ::unsetenv("XDG_STATE_HOME");
    }

    // --- refusals, through the wire surface ---------------------------------
    {
        json unknown;
        unknown["type"] = "credentials";
        unknown["id"] = 1;
        unknown["task"] = 999999;
        unknown["headers"] = json::array({"Authorization: Bearer x"});
        CHECK(daemon::dispatch(unknown)["ok"] == false);

        json no_task;
        no_task["type"] = "credentials";
        no_task["id"] = 2;
        no_task["headers"] = json::array({"Authorization: Bearer x"});
        json reply = daemon::dispatch(no_task);
        CHECK(reply["ok"] == false);
        CHECK(reply["error"].get<std::string>().find("task") != std::string::npos);

        // Nothing to install is an error, not a silent success -- answering "ok"
        // to an empty payload would tell a client the task is fixed when it is
        // exactly as broken as before.
        Behavior b;
        b.body = pattern_body(4 * 1024);
        TestServer s(b);
        TempDir dir;
        const int id = add_task(manager, s.url("/e.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Completed));

        json empty;
        empty["type"] = "credentials";
        empty["id"] = 3;
        empty["task"] = id;
        CHECK(daemon::dispatch(empty)["ok"] == false);

        std::string error;
        CHECK(manager.remove(id, error));
    }

    // --- a running task keeps the context its connections were built with ---
    {
        Behavior b;
        b.body = pattern_body(2 * 1024 * 1024);
        b.stall_ms_per_chunk = 30;
        b.chunk_bytes = 16 * 1024;
        TestServer s(b);
        TempDir dir;

        const int id = add_task(manager, s.url("/live.bin"), dir.path, 1);
        CHECK(wait_for_state(manager, id, daemon::TaskState::Downloading));

        std::string error;
        json creds;
        creds["headers"] = json::array({"Authorization: Bearer late"});
        CHECK(!manager.supply_credentials(id, creds, error));
        CHECK(error.find("running") != std::string::npos);

        CHECK(manager.cancel(id, error));
        CHECK(wait_for_state(manager, id, daemon::TaskState::Cancelled));
        CHECK(manager.remove(id, error));
    }
}

// ---------------------------------------------------------------------------

struct Area {
    const char* name;
    void (*run)();
};

static const Area kAreas[] = {
    {"proto",    area_proto},
    {"socket",   area_socket},
    {"dispatch", area_dispatch},
    {"version",  area_version},
    {"log",      area_log},
    {"server",   area_server},
    {"headers",  area_headers},
    {"segments", area_segments},
    {"download", area_download},
    {"resume",   area_resume},
    {"retry",    area_retry},
    {"media",    area_media},
    {"push",     area_push},
    {"mirrors",  area_mirrors},
    {"tuner",    area_tuner},
    {"rate",     area_rate},
    {"manager",  area_manager},
    {"cookies",  area_cookies},
    {"persist",  area_persistence},
    {"creds",    area_credentials},
    {"category",  area_categories},
    {"catrules", area_category_rules},
};

int main(int argc, char** argv) {
    // The suite is noisy at info level and the noise is not the subject.
    if (!std::getenv("SIPHON_LOG")) set_log_level(LogLevel::Error);

    // The daemon persists its task list under $XDG_STATE_HOME, falling back to
    // $HOME/.local/state. Point *both* at a scratch directory so a test run
    // never touches -- or restores from -- the list belonging to the siphond the
    // developer is actually using. Per-pid, so two runs at once do not share one.
    //
    // HOME as well as XDG_STATE_HOME because several tests deliberately unset
    // XDG_STATE_HOME to prove the fallback works, and the fallback is exactly
    // the path that leads to the real one.
    const std::string scratch = std::filesystem::temp_directory_path().string() +
                                "/siphon-tests-" + std::to_string(::getpid());
    const std::string scratch_home = scratch + "/home";
    std::error_code ignored;
    std::filesystem::create_directories(scratch_home, ignored);
    ::setenv("XDG_STATE_HOME", scratch.c_str(), 1);
    ::setenv("HOME", scratch_home.c_str(), 1);

    const char* want = argc >= 2 ? argv[1] : nullptr;
    if (want && !std::strcmp(want, "--list")) {
        for (const Area& a : kAreas) std::printf("%s\n", a.name);
        return 0;
    }

    bool ran = false;
    for (const Area& a : kAreas) {
        if (want && std::strcmp(want, a.name) != 0) continue;
        a.run();
        // Put the sandbox back before the next area. Tests that exercise the
        // fallback have to unset XDG_STATE_HOME to do it, and an area that
        // forgets to restore it would silently hand the real state directory to
        // every area after it -- which is how a test run once ate a developer's
        // download queue. Re-asserting here makes that impossible to reintroduce
        // one unsetenv at a time.
        ::setenv("XDG_STATE_HOME", scratch.c_str(), 1);
        ::setenv("HOME", scratch_home.c_str(), 1);
        ran = true;
    }

    std::error_code cleanup;
    std::filesystem::remove_all(scratch, cleanup);

    if (!ran) {
        std::printf("no such area: %s (try --list)\n", want);
        return 2;
    }
    std::printf("%s: %d/%d checks passed%s%s\n",
                g_fail ? "FAIL" : "PASS", g_run - g_fail, g_run,
                want ? "  in " : "", want ? want : "");
    return g_fail ? 1 : 0;
}
