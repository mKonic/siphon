#pragma once
// What the daemon needs from a task, whatever kind of task it is.
//
// There are two kinds now: a ranged HTTP download this project implements, and
// a yt-dlp subprocess it drives. They share almost nothing -- one owns a
// curl_multi and writes at absolute offsets, the other reads lines from a pipe
// and has no idea where the bytes are going -- so the shared surface is
// deliberately this small. Everything the manager does to a task is here, and
// everything either kind does that the other cannot is not.
//
// Both run on their task's own thread and block in run(). The pause and cancel
// flags are the only things touched from another thread, which is why they are
// requests rather than commands: the transfer notices at a point where stopping
// leaves the file resumable.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace siphon::task {

struct Progress {
    int64_t downloaded = 0;
    int64_t total = -1;
    double bytes_per_sec = 0;
    int connections = 0;
    int segments = 0;
    // Connections that died and were started again over this run. A download
    // waiting out a backoff has no connections and no rate, which is exactly
    // what a wedged one looks like; without a number here the two are
    // indistinguishable and the working case reads as the broken one.
    int retries = 0;
};

enum class Outcome { Completed, Paused, Cancelled, Failed };

// Which engine runs a task. Not a guess the daemon makes: a media site's page
// URL and a direct link to a file are indistinguishable without asking the
// network, and getting it wrong means either downloading an HTML page as if it
// were a video or handing a 4 GB ISO to a program that will try to find a video
// in it. The client says which it means.
// Push is the one that runs the other way: a `blob:` or `data:` URL names bytes
// that exist only inside the page that made them, so there is no request the
// daemon could make to get them. The client reads them and streams them in, and
// the daemon still does everything else a task gets -- a name, a folder, a row
// in the same list.
enum class TaskKind { Http, Media, Push };

const char* to_string(TaskKind kind);
// Http for anything unrecognised, so an older client's absent field and a
// misspelling both land on the engine that has been there since v1.
TaskKind task_kind_from_name(std::string_view name);

class Transfer {
public:
    virtual ~Transfer() = default;

    // Everything that has to happen before bytes move and that can still fail
    // for a reason worth reporting: the probe, the output path, the segment map.
    virtual std::expected<void, std::string> prepare() = 0;

    // Run to completion, pause or failure. Blocking.
    virtual Outcome run(std::string& error) = 0;

    // Changeable while running, because the manager re-divides a daemon-wide
    // limit whenever the set of running tasks changes. A transfer that cannot
    // change it mid-flight says so by ignoring this after it has started, which
    // is honest -- the alternative is restarting a download to apply a number.
    virtual void set_max_rate(int64_t bytes_per_sec) = 0;

    virtual void request_pause() = 0;
    virtual void request_cancel() = 0;

    virtual Progress progress() const = 0;

    // Persist whatever makes this resumable. Called periodically by run() and at
    // pause; exposed so a daemon shutting down can persist before it exits.
    virtual void save_state() = 0;

    // Where the file is going. Empty until prepare() has decided, and for a
    // media transfer not fully known until the child says so -- a title becomes
    // a filename inside yt-dlp, not out here.
    virtual const std::filesystem::path& output_path() const = 0;
};

}  // namespace siphon::task
