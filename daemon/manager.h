#pragma once
// The daemon's set of downloads.
//
// This is the thing that outlives every client. A browser extension, a CLI
// invocation and a GUI window all come and go; the transfers do not, and that
// separation is the reason the architecture is shaped this way at all.
//
// Threading: one thread per running download (it blocks in curl_multi), plus a
// broadcaster that pushes progress to subscribed clients on a timer. Everything
// touching the task table takes m_mutex; the tasks themselves are only ever
// reached through it.

#include "core/http/cookie_jar.h"
#include "core/task/download.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace siphon::daemon {

enum class TaskState { Queued, Probing, Downloading, Paused, Completed, Failed, Cancelled };
const char* to_string(TaskState state);

struct TaskSnapshot {
    int id = 0;
    std::string url;
    std::string filename;
    std::string path;
    TaskState state = TaskState::Queued;
    std::string error;
    int64_t downloaded = 0;
    int64_t total = -1;
    double rate = 0;
    int connections = 0;
    int segments = 0;
    // Dead connections this run has already recovered from. Non-zero means the
    // download is fighting the network and winning, which reads very differently
    // from the zero rate and zero connections a backoff otherwise shows.
    int retries = 0;
    task::TaskKind kind = task::TaskKind::Http;
    // Set on a task that was restored from disk having originally been given
    // browser credentials. Those are not persisted, so resuming it now would
    // 401 -- a client that can supply them again should, before it does.
    bool needs_credentials = false;

    nlohmann::json to_json() const;
    // Just enough to draw a progress bar. Progress is pushed several times a
    // second to every subscriber, and Chrome refuses any frame over 1 MiB, so
    // the pushed form is deliberately not the full one.
    nlohmann::json to_progress_json() const;
};

class Manager {
public:
    Manager();
    ~Manager();
    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;

    // The daemon's one instance. A singleton because the socket handlers are
    // free functions on many threads and all of them mean the same table.
    static Manager& instance();

    // Returns the new task id, or -1 with `error` set.
    int add(const nlohmann::json& request, std::string& error);

    // Replace a task's request context -- the captured headers and the cookies.
    // The daemon cannot recover these itself after a restart, by design; only a
    // client still holding a browser session can. Takes the same "headers" and
    // "cookies" fields `add` does. Refused while the task is running, because
    // the curl handles have already been built from the old context.
    bool supply_credentials(int id, const nlohmann::json& request, std::string& error);

    // Hand bytes to a task added with kind "push". `final` says no more are
    // coming, which is the only thing that can complete such a task -- there is
    // no Content-Length to count down to and no connection whose close means
    // "done". Refused for any other kind: a client pushing at an HTTP download
    // has confused two tasks, and silently dropping the bytes would hide it.
    bool push_bytes(int id, std::vector<uint8_t> bytes, bool final,
                    std::string& error);

    bool pause(int id, std::string& error);
    bool resume(int id, std::string& error);
    bool cancel(int id, std::string& error);
    // Forget a finished task. Refuses while it is still running -- removing a
    // live download would leave a thread writing to a file nobody is tracking.
    bool remove(int id, std::string& error);

    // Forget every task that has finished -- completed, failed or cancelled --
    // and return their ids. It skips the others rather than refusing when it
    // meets one: this is the "clear the list" verb, and most of what it is for
    // is clearing a list that still has something downloading in it.
    //
    // Queued and paused tasks are left alone as well, and that is the part
    // worth being deliberate about. Neither is running, so remove() would take
    // either, but a paused download owns a partial file and a segment map that
    // are the only reason it can be resumed. Clearing the list is a tidying
    // gesture, and a tidying gesture must not throw away work.
    //
    // One call rather than a client's loop over remove() so the decision about
    // which tasks are finished is made under the lock, against the table as it
    // is now -- a client's idea of that is however old its last list() was, and
    // a download that finished in between would be missed by a loop working
    // from the older answer.
    std::vector<int> clear_finished();

    // Show a task's file in the desktop's file manager. The path is this
    // table's own record of where the bytes went; nothing about it comes from
    // the caller, which is what makes this safe to expose to a browser.
    //
    // Refuses when the task has no file yet, and when a finished task's file
    // has since been moved or deleted. Succeeding means the desktop was asked,
    // not that a window is open -- a file manager can take seconds to start and
    // nothing here waits for one.
    bool reveal(int id, std::string& error);

    std::vector<TaskSnapshot> list() const;
    bool snapshot(int id, TaskSnapshot& out) const;

    // How many downloads run at once. The rest wait in the queue. This is a
    // policy number rather than a measured one -- unlike the per-download
    // connection count, which the tuner works out -- because it trades one
    // user's patience against another's and only they can rank those.
    void set_max_active(int n);
    int max_active() const;

    using Subscriber = std::function<void(const nlohmann::json&)>;
    int subscribe(Subscriber sub);
    void unsubscribe(int token);

    // Bytes per second across every running download. 0 is unlimited. Shared
    // out between the running tasks, so the *machine* obeys the number.
    void set_speed_limit(int64_t bytes_per_sec);
    int64_t speed_limit() const;

    // File finished downloads into Video/Programs/Documents/... under whatever
    // directory they were headed for. Daemon-wide rather than per-client: the
    // extension starts most downloads, so a rule only the GUI applied would sort
    // half of them and leave the rest loose. Applies to tasks added from here
    // on; a task already queued keeps the directory it was given.
    void set_sort_by_type(bool on);
    bool sort_by_type() const;

    // What those folders are called, and which kind an extension counts as. The
    // daemon is the authority because it is the half that creates the directory;
    // clients read these back so a sidebar heading and a folder on disk cannot
    // disagree. Merge semantics and validation live in CategoryRules -- this
    // just holds it and persists it.
    bool merge_category_rules(const nlohmann::json& request, std::string& error);
    CategoryRules category_rules() const;

    // Where the task list is kept between runs.
    static std::filesystem::path state_path();

    // The yt-dlp this daemon would run: $SIPHON_YTDLP, or the one on PATH.
    // Which binary that is belongs to the machine the daemon is installed on, so
    // it lives in the unit file next to it rather than in a request a browser
    // could send.
    static std::string media_program();
    // Whether media tasks will work at all here. `ping` reports it so a client
    // can stop offering a choice that is going to be refused, which is a much
    // better answer than a task in the list that failed.
    static bool media_available();

    // True when nothing is running, nothing is queued and nobody is listening.
    // A socket-activated daemon has no reason to stay resident in that state --
    // but it has every reason to stay while a single byte is still moving.
    bool idle() const;

    // Stop everything and persist what can be resumed. Called on SIGTERM.
    void shutdown();

private:
    struct Task;

    // Parse the "headers" and "cookies" of an `add` or `credentials` frame into
    // a task, replacing whatever was there. Returns true if what arrived
    // actually contained a credential -- a bare User-Agent does not stop a task
    // needing a session. One implementation for both verbs, so a header the one
    // accepts cannot be silently dropped by the other.
    bool install_context_locked(Task& task, const nlohmann::json& request);

    void pump_queue_locked();
    void start_locked(std::shared_ptr<Task> task);
    void broadcast_loop();
    void persist_locked() const;
    void restore();
    void apply_speed_limit_locked();
    void notify(const nlohmann::json& message);
    TaskSnapshot snapshot_locked(const Task& task) const;

    mutable std::mutex m_mutex;
    std::map<int, std::shared_ptr<Task>> m_tasks;
    int m_next_id = 1;
    int m_max_active = 4;
    int64_t m_speed_limit = 0;
    bool m_sort_by_type = false;
    CategoryRules m_rules;

    std::map<int, Subscriber> m_subscribers;
    int m_next_subscriber = 1;

    std::thread m_broadcaster;
    std::condition_variable m_wake;
    std::atomic<bool> m_stopping{false};
};

}  // namespace siphon::daemon
