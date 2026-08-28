#pragma once
// Wire protocol shared by siphond, siphon-host, the CLI, and any later GUI.
// Header-only and dependency-free on purpose: siphon-host must be a tiny
// binary that links almost nothing, and every peer compiles this same file so
// the sides cannot drift.
//
// --- framing ----------------------------------------------------------------
//
//   [u32 length][JSON body]
//
// The length is in **native byte order**, not network order. That is not a
// choice: Chrome's native messaging protocol specifies native order, and this
// hop has to match it exactly. The unix-socket hop then uses the same framing
// so siphon-host is a near-transparent re-framer rather than a translator --
// it reads a frame from stdin and writes the same bytes to the socket.
//
// JSON on both hops is likewise forced by the Chrome side and then adopted for
// the socket. mem-manager makes the opposite call -- a packed binary protocol --
// because its frames carry megabytes of scan results and the encoding cost is
// the download. siphon's frames are small control messages; the bytes that
// matter never touch this protocol at all, they go straight from a socket to
// the output file. So the tradeoff lands the other way here.
//
// --- version axes -----------------------------------------------------------
//
// Four of them, and keeping them independent is the point. Same shape as
// mem-manager, which took it from KernelSU, which has the same problem: a half
// the user installs and a half that updates itself, shipped separately.
//
//   kVersion   -- the wire format, major.minor.patch. Hand-bumped, compared for
//                 EXACT equality. Changes only when the frames change.
//   build      -- 10000 + commit count, from scripts/version.sh. Monotonic,
//                 never hand-maintained, identical formula in every artifact.
//                 Never used to decide compatibility -- only to say *which*
//                 side is out of date, which is the thing a user can act on.
//   name       -- git describe, for humans. Decides nothing.
//   Feature    -- what this daemon can actually do. A client asks "is feature N
//                 supported" instead of "is the version at least X", so a new
//                 optional capability does not force a wire break.
//
// KernelSU learned the last one the hard way: before it had feature IDs, every
// optional capability meant another "minimum supported version" constant and a
// table of which build had what. Its `KSU_FEATURE_MAX` trick is what is copied
// here -- report the count, and feature N is supported iff N < count.
//
// A mismatch message must name the artifact ("siphond (build 10042) is older
// than the extension (build 10061) -- rebuild and reinstall siphond"), never
// quote a protocol number at someone who cannot map it onto anything installed.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <errno.h>
#  include <unistd.h>
#endif

namespace siphon::proto {

// --- the thing frames are read from and written to ---------------------------
//
// A file descriptor on Linux and a kernel object HANDLE on Windows. It lives
// here, in the one header every artifact already includes, rather than in
// core/platform: this header is header-only and depends on nothing, and giving
// it a `#include "core/..."` would be the first crack in that. siphon-host is
// the reason -- it is deliberately a tiny binary that links almost nothing, and
// what it does is move frames between two handles.
//
// -1 is the invalid value on both: INVALID_HANDLE_VALUE is (HANDLE)-1, and
// INVALID_SOCKET is (SOCKET)~0, which is also -1 once it is an intptr_t. So one
// constant covers named pipes, sockets and descriptors alike.
#ifdef _WIN32
using Handle = std::intptr_t;
#else
using Handle = int;
#endif
inline constexpr Handle kInvalidHandle = -1;

// --- protocol version -------------------------------------------------------
//
// --- how the wire got here --------------------------------------------------
// v1.0.0: ping/add/list/pause/resume/cancel/remove/subscribe. Progress arrives
//         as unsolicited Event frames after subscribe rather than as replies to
//         a poll, because the predecessor to this project polled once a minute
//         to draw a badge number and that is the entire reason its UI felt
//         dead. A push protocol is the fix, and it has to be in the first
//         version because retrofitting it means every client changes.
// v1.1.0: `limit`, and `add` accepts max_rate. A speed limit belongs on the
//         wire rather than in a config file because the thing that knows a
//         download should slow down is usually a person watching it, and they
//         are looking at a client.
// v1.2.0: `credentials`, and `list` reports needs_credentials. The daemon keeps
//         the task list across a restart but deliberately drops the session
//         credentials with it, so a restored authenticated download has no way
//         to authenticate. It cannot recover them itself -- only the browser
//         still has them -- so it says which tasks are missing them and takes
//         them back from whichever client can supply them.
// v1.3.0: `config`, and `add` accepts sort_by_type. Filing downloads into
//         folders by kind lives in the daemon rather than in each client,
//         because the browser extension starts most of them and a rule only the
//         GUI applied would sort half the library.
// v1.4.0: `config` gains `folders` and `extensions`. The folder names and the
//         extension table were compiled in, so someone who wanted `Films/`, or
//         wanted `.deb` filed somewhere other than Programs, had nowhere to say
//         so. Both are merge-semantics maps of overrides rather than
//         replacements, and the daemon hands them back so the heading a client
//         lists a download under and the folder it is actually in agree.
// v1.5.0: `add` accepts `kind` ("http" or "media") and `format`; `list` reports
//         `kind`; `ping` reports `media` -- whether the daemon can actually run
//         yt-dlp on this machine. A media site's page and a direct link to a
//         file are indistinguishable without fetching one, so the *client* says
//         which it means rather than the daemon guessing; and a client that
//         offers the choice has to be able to find out whether it is offering
//         something that will work.
// v1.6.0: `list` and the progress push report `retries` on a task that has had
//         to restart a dead connection. The engine now survives a dropped
//         connection instead of failing the download, and the moment it does
//         that a waiting task has no connections and no rate -- identical on the
//         wire to one that has hung. Clients need the one number that tells
//         those apart, and they need it on the progress frame, because that is
//         the only thing most of them read while a download runs.
// v1.7.0: `add` accepts kind "push", and `push` carries the bytes for one. A
//         `blob:` or `data:` URL names something that exists only inside the
//         page that made it -- there is no request the daemon could make to
//         fetch it, however much of the browser's state it replays. So for
//         those, and only those, the direction reverses: the client reads the
//         bytes and streams them in, and the daemon does the part it is for --
//         naming the file, filing it by kind, reporting it in the same list.
// v1.8.0: `add` accepts `mirrors`, `sha256` and `metalink`. Segments already did
//         not care which host filled them -- the map is offsets, not
//         connections -- so more than one source was always a matter of telling
//         the engine about them. The digest is what makes that safe: with
//         several origins filling one file, "did every one of them serve the
//         same bytes" stops being rhetorical.
// v1.9.0: `clear` forgets every finished task at once, and `reveal` shows a
//         task's file in the desktop's file manager. Both exist because the
//         browser half cannot do them: a popup can loop `remove` over what it
//         last saw, but what it last saw is a second old and it would be
//         deciding "finished" itself, and an extension cannot open a file
//         manager at all. `reveal` deliberately takes a task id and never a
//         path -- the path is the daemon's own record of where it put the file,
//         so no client can talk it into opening something else.
inline constexpr uint8_t kVersionMajor = 1;
inline constexpr uint8_t kVersionMinor = 9;
inline constexpr uint8_t kVersionPatch = 0;
static_assert(kVersionMinor <= 9 && kVersionPatch <= 9,
              "roll over instead: .9 is followed by the next minor, not by .10");
inline constexpr uint16_t kVersion =
    (uint16_t)(kVersionMajor * 100 + kVersionMinor * 10 + kVersionPatch);

// "1.0.0", for anything a person reads. A packed 100 in an error message is
// worse than no number at all.
inline std::string version_string(uint16_t v = kVersion) {
    return std::to_string(v / 100) + "." +
           std::to_string((v / 10) % 10) + "." +
           std::to_string(v % 10);
}

// Optional capabilities, in the order they were added -- **append only**. The
// daemon reports kFeatureCount; a client supports feature f against that daemon
// iff `(uint32_t)f < reported_count`. Inserting in the middle renumbers every
// feature after it and silently changes what an older peer thinks it is asking
// for, so new entries go immediately before Count and nowhere else.
enum class Feature : uint32_t {
    HttpDownload = 0,  // plain ranged HTTP(S) GET into a preallocated file
    Resume,            // sidecar segment map + validator revalidation
    DynamicSegments,   // in-flight re-splitting, not a fixed carve-up
    HeaderReplay,      // replay a captured browser request context verbatim
    SpeedLimit,        // `limit`, and per-task max_rate on `add`
    Persistence,       // the task list survives a daemon restart
    CredentialRefresh, // `credentials`: re-supply a restored task's context
    CategoryFolders,   // `config`: file downloads into folders by file kind
    CategoryRules,     // `config`: rename those folders, remap an extension
    MediaDownload,     // `add` kind:"media" -- hand the URL to yt-dlp
    RetrySurvival,     // a dead connection is retried, and `retries` is reported
    PushedBytes,       // `add` kind:"push" + `push`: the client supplies the body
    Mirrors,           // `add` mirrors/sha256/metalink: several sources, verified
    ClearFinished,     // `clear`: forget every finished task in one request
    Reveal,            // `reveal`: show a task's file in the file manager
    Count
};
inline constexpr uint32_t kFeatureCount = (uint32_t)Feature::Count;

// The largest chunk a client should put in one `push`. Not a protocol limit --
// kMaxFrameFromBrowser is -- but base64 costs a third on top, and a client that
// filled a 64 MiB frame would produce one this daemon must reject. Eight
// mebibytes of body is about 10.7 of JSON, which leaves room for the envelope
// and keeps a big paste from becoming one enormous allocation on both sides.
inline constexpr uint32_t kMaxPushChunk = 8u << 20;

// --- framing limits ---------------------------------------------------------
//
// Chrome's limits are asymmetric and both are hard: a frame the host writes to
// the browser may not exceed 1 MiB, while the browser may send up to 64 MiB.
// The small one is the one that constrains design -- it is why progress is
// pushed as deltas and why `list` returns a summary rather than every segment
// of every task. A daemon that grows a task list past 1 MiB of JSON would
// otherwise start failing at exactly the moment it is busiest.
inline constexpr uint32_t kMaxFrameToBrowser   = 1u << 20;    // 1 MiB
inline constexpr uint32_t kMaxFrameFromBrowser = 64u << 20;   // 64 MiB
inline constexpr uint32_t kMaxFrame            = kMaxFrameFromBrowser;

// The native messaging host id. Must match the filename of the manifest in
// ~/.config/google-chrome/NativeMessagingHosts/ and the name field inside it.
inline constexpr const char* kHostId = "com.siphon.host";

// --- message types ----------------------------------------------------------
// Requests carry "type" and an "id" that the reply echoes back. Events carry
// "type" and no id -- an unsolicited frame the daemon may write at any point
// between replies, so a client reads frames in a loop and dispatches on the
// presence of an id rather than assuming the next frame is its answer.
namespace msg {
// client -> daemon
inline constexpr const char* kPing      = "ping";
inline constexpr const char* kAdd       = "add";
inline constexpr const char* kList      = "list";
inline constexpr const char* kPause     = "pause";
inline constexpr const char* kResume    = "resume";
inline constexpr const char* kCancel    = "cancel";
inline constexpr const char* kRemove    = "remove";
// Forget every finished task in one request. Takes nothing; replies with the
// ids it removed, so a client can reconcile without a second `list`. Running
// and queued tasks are left alone -- "clear the list" has never meant "abandon
// what is downloading", and a verb that did both would be the one destructive
// thing in this protocol wearing the name of the harmless one.
inline constexpr const char* kClear     = "clear";
// Show a task's file to the user in whatever the desktop browses files with.
// Takes "task" and no path: the daemon reveals what its own record says it
// wrote, so a client cannot use this to open an arbitrary location.
inline constexpr const char* kReveal    = "reveal";
inline constexpr const char* kSubscribe = "subscribe";
inline constexpr const char* kLimit     = "limit";
// Re-supply the request context for a task that lost it across a restart.
// Same "headers" and "cookies" shape as `add`, plus the task id.
inline constexpr const char* kCredentials = "credentials";
// Daemon-wide preferences that are not limits. Currently sort_by_type.
inline constexpr const char* kConfig = "config";
// Bytes for a task added with kind "push", which the daemon cannot fetch for
// itself. Carries "task", base64 "data", and "final" on the last one.
inline constexpr const char* kPush = "push";
// daemon -> client, unsolicited
inline constexpr const char* kProgress  = "progress";
inline constexpr const char* kTaskState = "task";
// Tasks that are gone: carries "ids", an array. A `remove` or a `clear` from
// one client is invisible to every other one without this -- a GUI left open
// beside a browser kept drawing rows for downloads the extension had already
// cleared, because the reply that lists them only ever reaches the client that
// asked. It is a separate type rather than a "removed" value on kTaskState so
// that a client which does not know it ignores the frame outright instead of
// displaying a state it cannot name.
inline constexpr const char* kTaskGone  = "task-gone";
}  // namespace msg

// --- where the daemon listens ------------------------------------------------
//
// On Linux: $XDG_RUNTIME_DIR is a tmpfs the session owns, mode 0700, wiped at
// logout -- exactly the lifetime a control socket wants. Falling back to /tmp
// would put a predictable path in a world-writable directory, so the fallback
// is per-uid and the daemon still checks the peer's credentials.
//
// On Windows there is no such directory and no unix socket worth using: the
// endpoint is a named pipe, whose name lives in a flat kernel namespace and
// whose access control is an ACL on the pipe rather than a mode on a directory.
// The name is per-user for the same reason the path is -- two people logged into
// one machine must not land on the same daemon. See design/porting-windows.md
// for why named pipes and not AF_UNIX-on-Winsock.
//
// The daemon, the CLI, the relay and the GUI all call this, so it is the single
// place the two platforms disagree about what "the endpoint" is.
inline std::string socket_path() {
#ifdef _WIN32
    // \\.\pipe\ is the only namespace a client can open by name. The username
    // is appended rather than the SID: it is what a person sees in an error
    // message, and the pipe's ACL -- not its name -- is what keeps other users
    // out. Truncated to keep the whole name inside the 256-character limit.
    char user[64] = "user";
    DWORD len = sizeof(user);
    ::GetUserNameA(user, &len);
    return std::string("\\\\.\\pipe\\siphon-") + user;
#else
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt)
        return std::string(rt) + "/siphon/sock";
    return "/tmp/siphon-" + std::to_string(getuid()) + "/sock";
#endif
}

// --- frame I/O --------------------------------------------------------------
// Blocking, handle-based, and deliberately dumb. Both the stdio hop (Chrome)
// and the control-endpoint hop use these. Partial reads and writes are the
// normal case on a pipe, not an error, so every call loops.
//
// Windows note: ReadFile/WriteFile on a *blocking* handle is the direct
// equivalent of read/write here, and both stdio and a synchronous named pipe
// are blocking handles. The daemon's accept loop needs overlapped I/O and
// therefore does not use these -- that asymmetry is on purpose and is described
// in design/porting-windows.md. A broken pipe reports ERROR_BROKEN_PIPE from
// ReadFile, which is the EOF case, not an error case.

enum class FrameResult { Ok, Closed, Error, TooLarge };

inline bool read_exact(Handle h, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    while (len > 0) {
#ifdef _WIN32
        DWORD got = 0;
        const DWORD want = (DWORD)(len > 0x10000000 ? 0x10000000 : len);
        if (!::ReadFile((HANDLE)h, p, want, &got, nullptr)) return false;
        if (got == 0) return false;                     // clean EOF
        p += got;
        len -= (size_t)got;
#else
        ssize_t n = ::read(h, p, len);
        if (n == 0) return false;                       // clean EOF
        if (n < 0) { if (errno == EINTR) continue; return false; }
        p += n;
        len -= (size_t)n;
#endif
    }
    return true;
}

inline bool write_exact(Handle h, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    while (len > 0) {
#ifdef _WIN32
        DWORD put = 0;
        const DWORD want = (DWORD)(len > 0x10000000 ? 0x10000000 : len);
        if (!::WriteFile((HANDLE)h, p, want, &put, nullptr)) return false;
        if (put == 0) return false;
        p += put;
        len -= (size_t)put;
#else
        ssize_t n = ::write(h, p, len);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        p += n;
        len -= (size_t)n;
#endif
    }
    return true;
}

// Reads one frame into `out`. Closed is a normal end of stream, not a failure:
// Chrome closes the port by closing stdin, and that is how a host learns to
// exit.
inline FrameResult read_frame(Handle h, std::string& out,
                              uint32_t max = kMaxFrame) {
    uint32_t len = 0;
    if (!read_exact(h, &len, sizeof(len))) return FrameResult::Closed;
    if (len > max) return FrameResult::TooLarge;
    out.resize(len);
    if (len && !read_exact(h, out.data(), len)) return FrameResult::Error;
    return FrameResult::Ok;
}

// One writev-shaped pair of writes rather than building a combined buffer --
// the body can be large and copying it to prepend four bytes is pure waste.
inline FrameResult write_frame(Handle h, std::string_view body,
                               uint32_t max = kMaxFrame) {
    if (body.size() > max) return FrameResult::TooLarge;
    uint32_t len = (uint32_t)body.size();
    if (!write_exact(h, &len, sizeof(len))) return FrameResult::Error;
    if (len && !write_exact(h, body.data(), len)) return FrameResult::Error;
    return FrameResult::Ok;
}

}  // namespace siphon::proto
