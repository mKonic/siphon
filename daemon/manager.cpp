#include "daemon/manager.h"

#include "core/log.h"
#include "core/platform/platform.h"
#include "core/proc/child.h"
#include "core/task/media_download.h"
#include "core/task/push_receive.h"
#include "proto/siphon_proto.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>

using nlohmann::json;
namespace P = siphon::proto;

namespace siphon::daemon {

const char* to_string(TaskState state) {
    switch (state) {
        case TaskState::Queued:      return "queued";
        case TaskState::Probing:     return "probing";
        case TaskState::Downloading: return "downloading";
        case TaskState::Paused:      return "paused";
        case TaskState::Completed:   return "completed";
        case TaskState::Failed:      return "failed";
        case TaskState::Cancelled:   return "cancelled";
    }
    return "unknown";
}

json TaskSnapshot::to_json() const {
    json j;
    j["id"] = id;
    j["url"] = url;
    j["filename"] = filename;
    j["path"] = path;
    j["state"] = to_string(state);
    j["downloaded"] = downloaded;
    j["total"] = total;
    j["rate"] = rate;
    j["connections"] = connections;
    j["segments"] = segments;
    // Which engine has it. A client shows a media task differently -- there is
    // no connection count to draw and no segment map to explain -- and it has no
    // other way to know.
    j["kind"] = task::to_string(kind);
    // Only when it is not zero. Most downloads never lose a connection, and a
    // "retries: 0" on every task would be noise a client has to filter out
    // before it can decide whether to say anything.
    if (retries > 0) j["retries"] = retries;
    if (needs_credentials) j["needs_credentials"] = true;
    if (!error.empty()) j["error"] = error;
    return j;
}

json TaskSnapshot::to_progress_json() const {
    // Five fields, not fifteen. This goes out several times a second to every
    // subscriber and Chrome hard-rejects any frame over 1 MiB, so a busy daemon
    // must not grow its progress frame in proportion to how busy it is.
    json j;
    j["id"] = id;
    j["state"] = to_string(state);
    j["downloaded"] = downloaded;
    j["total"] = total;
    j["rate"] = rate;
    // Six now. A download waiting out a backoff reports zero bytes per second
    // and looks hung, and the progress push is the only thing most clients read
    // while a download is running -- so the one bit that distinguishes fighting
    // from stuck has to travel with it rather than with the full list.
    if (retries > 0) j["retries"] = retries;
    // Eight, and these two for the same reason. The connection count is the one
    // number that moves while a download runs -- it is what the ramp is doing --
    // and it was reaching clients only on a full `list`, so the desktop app drew
    // "Connections: --" through the whole of a download that was busy opening
    // and closing them. Only when nonzero, so a finished or media task, which
    // has neither, still costs nothing.
    if (connections > 0) j["connections"] = connections;
    if (segments > 0) j["segments"] = segments;
    return j;
}

// One download and everything the daemon knows about it.
struct Manager::Task {
    int id = 0;
    task::DownloadSpec spec;
    TaskState state = TaskState::Queued;
    std::string error;

    // Whichever engine this task's kind calls for. The manager talks to it
    // through Transfer and never asks which one it got -- a task table that
    // branched on the engine per verb would grow a second branch every time a
    // third kind turned up.
    std::unique_ptr<task::Transfer> transfer;
    std::thread thread;

    // Lives as long as the task, and is deleted with it. A jar full of session
    // cookies must not outlive the download that needed it.
    http::CookieJar jar;

    // The last values seen while the Download object was alive. A finished
    // download's object is torn down, so list() has to answer from these.
    int64_t downloaded = 0;
    int64_t total = -1;
    std::string filename;
    std::string path;

    // Whether this task was given a browser context when it was added. The bool
    // is persisted; nothing that was *in* the context ever is. That is the whole
    // trick -- "this download needs a session" is not itself a secret, so the
    // daemon can remember the problem across a restart without keeping the
    // thing that would make remembering it dangerous.
    bool had_credentials = false;
    // Restored, once had credentials, and has none now.
    bool needs_credentials = false;

    bool running() const {
        return state == TaskState::Probing || state == TaskState::Downloading;
    }
};

Manager::Manager() {
    restore();
    m_broadcaster = std::thread([this] { broadcast_loop(); });
}

std::filesystem::path Manager::state_path() {
    return plat::state_dir() / "tasks.json";
}

std::string Manager::media_program() {
    if (const char* program = std::getenv("SIPHON_YTDLP"); program && *program)
        return program;
    return "yt-dlp";
}

bool Manager::media_available() {
    // Looked up every time rather than cached at start. This daemon is started
    // by socket activation and then stays resident for days; caching would mean
    // installing yt-dlp did not take effect until somebody worked out that the
    // daemon needed restarting.
    return proc::Child::executable_exists(media_program());
}

// Everything except the credentials.
//
// The captured headers and the cookie jar are deliberately NOT written here.
// They are session credentials, and a download manager that leaves bearer
// tokens in a JSON file under ~/.local/state has turned a convenience into a
// liability that outlives the session by months. The cost is that a restored
// authenticated download has to be re-added from the browser, which is one
// click and is the honest trade.
void Manager::persist_locked() const {
    json tasks = json::array();
    for (const auto& [id, t] : m_tasks) {
        // A cancelled task is one the user threw away; keeping it would make it
        // reappear at every start.
        if (t->state == TaskState::Cancelled) continue;
        // An unfinished push cannot survive a restart and must not look as
        // though it might: its bytes lived in a page that is gone, its URL names
        // nothing this daemon could fetch, and `resume` on it would hang waiting
        // for a client that will never call. A finished one is kept -- by then
        // it is only a row saying a file exists.
        if (t->spec.kind == task::TaskKind::Push && t->state != TaskState::Completed)
            continue;
        json j;
        j["id"] = t->id;
        j["url"] = t->spec.url;
        j["save_dir"] = t->spec.save_dir.string();
        j["filename"] = t->spec.filename;
        j["connections"] = t->spec.connections;
        j["max_rate"] = t->spec.max_rate;
        j["sort_by_type"] = t->spec.sort_by_type;
        j["kind"] = task::to_string(t->spec.kind);
        if (!t->spec.media_format.empty()) j["format"] = t->spec.media_format;
        j["state"] = to_string(t->state);
        j["downloaded"] = t->downloaded;
        j["total"] = t->total;
        j["resolved_name"] = t->filename;
        j["path"] = t->path;
        // The fact that it needed a session, never the session. See
        // install_context_locked.
        j["had_credentials"] = t->had_credentials || t->needs_credentials;
        if (!t->error.empty()) j["error"] = t->error;
        tasks.push_back(std::move(j));
    }

    json doc;
    doc["format"] = 1;
    doc["next_id"] = m_next_id;
    doc["max_active"] = m_max_active;
    doc["speed_limit"] = m_speed_limit;
    doc["sort_by_type"] = m_sort_by_type;
    // Overrides only, and only the daemon-wide ones. They are deliberately not
    // written per task: a task restored after the folder names changed should be
    // filed under the names in force now, not under the ones that were current
    // when somebody clicked download last week.
    doc["categories"] = m_rules.to_json();
    doc["tasks"] = std::move(tasks);

    const auto path = state_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = std::filesystem::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            LOG_WARN("cannot write {}", tmp.string());
            return;
        }
        out << doc.dump();
    }
    // Rename rather than write in place: a crash mid-write would otherwise
    // leave a truncated list that the next start cannot parse, losing every
    // unfinished download rather than the last few seconds of one.
    std::filesystem::rename(tmp, path, ec);
    if (ec) LOG_WARN("cannot replace {}: {}", path.string(), ec.message());
}

void Manager::restore() {
    const auto path = state_path();
    std::ifstream in(path, std::ios::binary);
    if (!in) return;

    json doc;
    try {
        in >> doc;
    } catch (const json::exception& e) {
        LOG_WARN("cannot read {}: {} -- starting with an empty list", path.string(),
                 e.what());
        return;
    }
    if (doc.value("format", 0) != 1) {
        LOG_WARN("{} is format {}, this build reads 1 -- starting with an empty list",
                 path.string(), doc.value("format", 0));
        return;
    }

    m_next_id = doc.value("next_id", 1);
    m_max_active = std::max(1, doc.value("max_active", 4));
    m_speed_limit = doc.value("speed_limit", (int64_t)0);
    m_sort_by_type = doc.value("sort_by_type", false);
    if (doc.contains("categories")) {
        std::string why;
        // A rule this build refuses is a rule that was written by a build that
        // did not, or by a hand-edit. Drop it and say which one rather than
        // starting with no task list at all -- the downloads are the valuable
        // half of this file and a folder name is not worth losing them over.
        if (!m_rules.merge_json(doc["categories"], why))
            LOG_WARN("ignoring the category rules in {}: {}", path.string(), why);
    }

    int restored = 0;
    for (const auto& j : doc.value("tasks", json::array())) {
        auto t = std::make_shared<Task>();
        t->id = j.value("id", 0);
        if (t->id <= 0) continue;
        t->spec.url = j.value("url", std::string());
        t->spec.save_dir = j.value("save_dir", std::string());
        t->spec.filename = j.value("filename", std::string());
        t->spec.connections = j.value("connections", 0);
        t->spec.max_rate = j.value("max_rate", (int64_t)0);
        t->spec.sort_by_type = j.value("sort_by_type", false);
        // Absent means http, which is what every task written before there was a
        // second kind is.
        t->spec.kind = task::task_kind_from_name(j.value("kind", std::string("http")));
        t->spec.media_format = j.value("format", std::string());
        t->downloaded = j.value("downloaded", (int64_t)0);
        t->total = j.value("total", (int64_t)-1);
        t->filename = j.value("resolved_name", std::string());
        t->path = j.value("path", std::string());
        t->error = j.value("error", std::string());

        // Anything that was moving comes back paused, never running. Restarting
        // it automatically would re-download over a link the user may no longer
        // want, and the control file beside the partial file means resuming is
        // one command away. Its credentials are gone, so an authenticated one
        // will need re-adding from the browser -- which the error will say.
        const auto was = j.value("state", std::string("paused"));
        t->state = was == "completed" ? TaskState::Completed
                 : was == "failed"    ? TaskState::Failed
                                      : TaskState::Paused;

        // A finished download does not need a session again; an unfinished one
        // that had one does, and cannot get it back on its own. Saying so in
        // `list` is the whole mechanism -- the daemon cannot fix this, so its
        // job is to make the problem visible to the one client that can.
        t->had_credentials = j.value("had_credentials", false);
        t->needs_credentials = t->had_credentials && t->state != TaskState::Completed;
        m_tasks[t->id] = std::move(t);
        ++restored;
        m_next_id = std::max(m_next_id, m_tasks.rbegin()->first + 1);
    }
    if (restored)
        LOG_INFO("restored {} tasks from {} (anything that was running is paused)",
                 restored, path.string());
}

void Manager::set_speed_limit(int64_t bytes_per_sec) {
    std::lock_guard lk(m_mutex);
    m_speed_limit = std::max<int64_t>(0, bytes_per_sec);
    apply_speed_limit_locked();
    persist_locked();
}

int64_t Manager::speed_limit() const {
    std::lock_guard lk(m_mutex);
    return m_speed_limit;
}

void Manager::set_sort_by_type(bool on) {
    std::lock_guard lk(m_mutex);
    m_sort_by_type = on;
    persist_locked();
}

bool Manager::sort_by_type() const {
    std::lock_guard lk(m_mutex);
    return m_sort_by_type;
}

bool Manager::merge_category_rules(const json& request, std::string& error) {
    std::lock_guard lk(m_mutex);
    if (!m_rules.merge_json(request, error)) return false;
    persist_locked();
    return true;
}

CategoryRules Manager::category_rules() const {
    std::lock_guard lk(m_mutex);
    return m_rules;
}

void Manager::apply_speed_limit_locked() {
    // A global limit is shared between the tasks that are actually moving, so
    // two downloads under a 1 MB/s cap get 500 KB/s each rather than 1 MB/s
    // each. A task with its own limit keeps it if it is stricter.
    int running = 0;
    for (const auto& [id, t] : m_tasks)
        if (t->running()) ++running;
    if (running == 0) return;

    const int64_t share = m_speed_limit > 0 ? std::max<int64_t>(1, m_speed_limit / running)
                                            : 0;
    for (auto& [id, t] : m_tasks) {
        if (!t->running() || !t->transfer) continue;
        const int64_t own = t->spec.max_rate;
        const int64_t effective = (share > 0 && own > 0) ? std::min(share, own)
                                                         : (share > 0 ? share : own);
        t->transfer->set_max_rate(effective);
    }
}

bool Manager::idle() const {
    std::lock_guard lk(m_mutex);
    if (!m_subscribers.empty()) return false;
    for (const auto& [id, t] : m_tasks)
        if (t->running() || t->state == TaskState::Queued) return false;
    return true;
}

Manager::~Manager() { shutdown(); }

Manager& Manager::instance() {
    static Manager manager;
    return manager;
}

void Manager::set_max_active(int n) {
    std::lock_guard lk(m_mutex);
    m_max_active = std::max(1, n);
    pump_queue_locked();
}

int Manager::max_active() const {
    std::lock_guard lk(m_mutex);
    return m_max_active;
}

int Manager::add(const json& request, std::string& error) {
    const auto url = request.value("url", std::string());
    if (url.empty()) {
        error = "add needs a \"url\"";
        return -1;
    }
    task::DownloadSpec spec;
    spec.url = url;
    // The client says which engine it means. Guessing from the URL would need
    // the network -- a media page and a direct link look the same until one is
    // fetched -- and guessing wrong is either an HTML page saved as a video or a
    // 4 GB ISO handed to a program looking for one.
    if (request.contains("kind")) {
        if (!request["kind"].is_string()) {
            error = "\"kind\" must be \"http\", \"media\" or \"push\"";
            return -1;
        }
        const auto kind = request["kind"].get<std::string>();
        if (kind != "http" && kind != "media" && kind != "push") {
            error = std::format(
                "unknown task kind \"{}\" -- \"http\", \"media\" or \"push\"", kind);
            return -1;
        }
        spec.kind = task::task_kind_from_name(kind);
    }

    // Only schemes libcurl will fetch and this engine understands. A `file://`
    // or `scp://` here would be the extension handing the daemon a local path
    // to copy, which is not what any of this is for. Media tasks are held to the
    // same rule: yt-dlp accepts a handful of exotic schemes, and none of them is
    // something a browser extension should be able to make this daemon open.
    //
    // A push is the exception, and only because its URL is not an address at
    // all -- nothing dereferences it. It is a label for a row in the list, and
    // the two schemes allowed are the two the daemon is being handed bytes for
    // *because* it cannot fetch them. Anything else would be a client claiming
    // it will supply a file it could have asked for directly.
    if (spec.kind == task::TaskKind::Push) {
        if (!url.starts_with("blob:") && !url.starts_with("data:")) {
            error = std::format(
                "a pushed task's URL must be blob: or data: -- {} is one siphond "
                "can fetch itself", url.substr(0, url.find(':')));
            return -1;
        }
    } else if (!url.starts_with("http://") && !url.starts_with("https://")) {
        error = std::format("unsupported URL scheme: {}", url.substr(0, url.find(':')));
        return -1;
    }
    spec.media_format = request.value("format", std::string());
    if (spec.kind == task::TaskKind::Media) {
        spec.media_program = media_program();
        // Refused here rather than at prepare(), so the client hears "not
        // installed" as the answer to its request instead of finding a task in
        // the list that failed for a reason it has to go and read.
        if (!proc::Child::executable_exists(spec.media_program)) {
            error = std::format("{} is not installed or is not on PATH -- media "
                                "downloads need it", spec.media_program);
            return -1;
        }
    }
    if (spec.kind == task::TaskKind::Push) {
        spec.content_type = request.value("content_type", std::string());
        spec.push_size = request.value("size", (int64_t)-1);
    }

    // Other places the same bytes can be had. Held to the same scheme rule as
    // the primary: a mirror list is a way for a client to hand the daemon URLs,
    // and `file://` in one would be the same trick by a longer route.
    if (request.contains("mirrors")) {
        if (!request["mirrors"].is_array()) {
            error = "\"mirrors\" must be an array of URLs";
            return -1;
        }
        for (const auto& m : request["mirrors"]) {
            if (!m.is_string()) {
                error = "every entry in \"mirrors\" must be a URL";
                return -1;
            }
            const auto mirror = m.get<std::string>();
            if (!mirror.starts_with("http://") && !mirror.starts_with("https://")) {
                error = std::format("unsupported mirror URL scheme: {}",
                                    mirror.substr(0, mirror.find(':')));
                return -1;
            }
            spec.mirrors.push_back(mirror);
        }
    }
    if (request.contains("sha256")) {
        if (!request["sha256"].is_string()) {
            error = "\"sha256\" must be a 64-character hex string";
            return -1;
        }
        auto digest = request["sha256"].get<std::string>();
        std::transform(digest.begin(), digest.end(), digest.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        // Refused rather than ignored. A typo in a digest that was quietly
        // dropped would leave the user believing the file was checked.
        if (digest.size() != 64 ||
            !std::all_of(digest.begin(), digest.end(),
                         [](unsigned char c) { return std::isxdigit(c); })) {
            error = "\"sha256\" must be 64 hex characters";
            return -1;
        }
        spec.expected_sha256 = digest;
    }
    spec.follow_metalink = request.value("metalink", false);
    spec.filename = request.value("filename", std::string());
    spec.save_dir = request.value("save_dir", std::string());
    if (spec.save_dir.empty()) spec.save_dir = plat::downloads_dir();
    // 0 means "measure it", which is the default the extension sends: the right
    // number is a property of the server and the link, not of a settings page.
    spec.connections = request.value("connections", 0);
    spec.max_rate = request.value("max_rate", (int64_t)0);

    std::lock_guard lk(m_mutex);
    // The daemon's setting is the default so a download started from the browser
    // is filed the same way one started from the GUI is. A client that means
    // something else says so explicitly.
    spec.sort_by_type = request.value("sort_by_type", m_sort_by_type);

    auto task = std::make_shared<Task>();
    task->id = m_next_id++;
    task->spec = std::move(spec);
    task->had_credentials = install_context_locked(*task, request);
    m_tasks[task->id] = task;

    LOG_INFO("task {}: queued {} ({} replayed headers)", task->id, task->spec.url,
             task->spec.context.headers.size());
    // A pushed task jumps the queue on purpose. max_active shares *bandwidth*
    // between downloads; a push uses none -- the bytes are already on this
    // machine and the client is holding them in a page's memory while it waits.
    // Making it queue behind four downloads would stall a tab to enforce a limit
    // that is not about anything it consumes.
    if (task->spec.kind == task::TaskKind::Push) start_locked(task);
    else pump_queue_locked();
    persist_locked();
    return task->id;
}

bool Manager::push_bytes(int id, std::vector<uint8_t> bytes, bool final,
                         std::string& error) {
    // All of it under the lock. The task thread clears `transfer` when it ends,
    // so touching the pointer outside the lock is a use-after-free waiting for a
    // client that pushes one chunk too many. It costs nothing to hold: push()
    // appends to a queue and wakes the task -- the disk write happens on that
    // task's own thread, not here.
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) {
        error = std::format("no task {}", id);
        return false;
    }
    auto& task = it->second;
    if (task->spec.kind != task::TaskKind::Push) {
        error = std::format("task {} is a {} download; it fetches its own bytes",
                            id, task::to_string(task->spec.kind));
        return false;
    }
    auto* sink = task->transfer ? dynamic_cast<task::PushReceive*>(task->transfer.get())
                                : nullptr;
    if (!sink) {
        error = std::format("task {} is no longer accepting bytes ({})", id,
                            to_string(task->state));
        return false;
    }
    if (!bytes.empty() && !sink->push(std::move(bytes), error)) return false;
    if (final) sink->finish();
    return true;
}

// Which header names are actually secret.
//
// The captured set is mostly not: User-Agent, Referer, Accept, Sec-Fetch-* are
// all reconstructible from the browser at any time, and a task carrying only
// those has lost nothing across a restart worth asking anyone about. These
// three are the ones that carry a session, and the distinction matters because
// a task flagged as needing credentials when it does not is a notification the
// user learns to ignore.
static bool is_credential_header(std::string_view line) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    std::string name(line.substr(0, colon));
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return name == "authorization" || name == "proxy-authorization" || name == "cookie";
}

bool Manager::install_context_locked(Task& task, const json& request) {
    task.spec.context.headers.clear();
    if (request.contains("headers") && request["headers"].is_array()) {
        for (const auto& h : request["headers"])
            if (h.is_string()) task.spec.context.headers.push_back(h.get<std::string>());
    }

    // Structured cookies, not a Cookie: header. libcurl then does per-request
    // domain and path matching the way a browser does, so a redirect to a CDN
    // does not carry the session cookie with it -- and does not lose it when it
    // should have been sent. See core/http/cookie_jar.h.
    std::vector<http::Cookie> cookies;
    if (request.contains("cookies") && request["cookies"].is_array()) {
        for (const auto& c : request["cookies"]) {
            if (!c.is_object()) continue;
            http::Cookie cookie;
            cookie.name = c.value("name", std::string());
            cookie.value = c.value("value", std::string());
            cookie.domain = c.value("domain", std::string());
            cookie.path = c.value("path", std::string("/"));
            cookie.secure = c.value("secure", false);
            cookie.http_only = c.value("httpOnly", false);
            cookie.expires = (int64_t)c.value("expirationDate", 0.0);
            if (!cookie.name.empty() && !cookie.domain.empty())
                cookies.push_back(std::move(cookie));
        }
    }

    task.spec.context.cookie_file.clear();
    if (!cookies.empty()) {
        // write() replaces the jar's contents, so a second call for the same
        // task swaps the session rather than accumulating two of them.
        if (auto ok = task.jar.write(cookies); ok)
            task.spec.context.cookie_file = task.jar.path().string();
        else
            LOG_WARN("task {}: {} -- continuing without cookies", task.id, ok.error());
    }

    if (!cookies.empty()) return true;
    for (const auto& h : task.spec.context.headers)
        if (is_credential_header(h)) return true;
    return false;
}

bool Manager::supply_credentials(int id, const json& request, std::string& error) {
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) {
        error = std::format("no task {}", id);
        return false;
    }
    auto& t = it->second;
    // The curl handles of a running download were built from the old context and
    // the requests are already in flight; swapping it underneath would apply to
    // some connections and not others.
    if (t->running()) {
        error = std::format("task {} is running -- pause it before replacing its "
                            "credentials", id);
        return false;
    }
    if (t->state == TaskState::Completed) {
        error = std::format("task {} already finished", id);
        return false;
    }
    const bool has_headers = request.contains("headers") && request["headers"].is_array()
                             && !request["headers"].empty();
    const bool has_cookies = request.contains("cookies") && request["cookies"].is_array()
                             && !request["cookies"].empty();
    if (!has_headers && !has_cookies) {
        error = "\"credentials\" needs \"headers\", \"cookies\", or both";
        return false;
    }

    const bool credentialed = install_context_locked(*t, request);
    t->had_credentials = credentialed;
    // Only claim the task is fixed if what arrived can actually authenticate it.
    // A client that sent nothing but a User-Agent has not solved the problem,
    // and saying it has just moves the 401 further away from its cause.
    t->needs_credentials = !credentialed;

    LOG_INFO("task {}: request context replaced ({} headers, cookies {}){}", id,
             t->spec.context.headers.size(),
             t->spec.context.cookie_file.empty() ? "no" : "yes",
             credentialed ? "" : " -- still without a credential");
    persist_locked();
    return true;
}

void Manager::pump_queue_locked() {
    int active = 0;
    for (const auto& [id, t] : m_tasks)
        if (t->running()) ++active;

    for (auto& [id, t] : m_tasks) {
        if (active >= m_max_active) break;
        if (t->state != TaskState::Queued) continue;
        start_locked(t);
        ++active;
    }
}

void Manager::start_locked(std::shared_ptr<Task> task) {
    if (task->thread.joinable()) task->thread.join();

    task->state = TaskState::Probing;
    task->error.clear();
    // The rules in force at the moment it actually starts, not the ones from
    // when it was added. Whether to sort at all stays the per-task decision the
    // client made; what the folders are called is a daemon-wide setting, and a
    // queued download picking up an old name would leave two spellings of the
    // same category side by side in one directory.
    task->spec.rules = m_rules;
    // The one place the engines are told apart. Everything after this line talks
    // to a Transfer and does not know or care which it got.
    switch (task->spec.kind) {
        case task::TaskKind::Media:
            task->transfer = std::make_unique<task::MediaDownload>(task->spec);
            break;
        case task::TaskKind::Push:
            task->transfer = std::make_unique<task::PushReceive>(task->spec);
            break;
        case task::TaskKind::Http:
            task->transfer = std::make_unique<task::Download>(task->spec);
            break;
    }

    task->thread = std::thread([this, task] {
        std::string error;
        task::Outcome outcome = task::Outcome::Failed;

        if (auto ready = task->transfer->prepare(); !ready) {
            error = ready.error();
        } else {
            {
                std::lock_guard lk(m_mutex);
                task->state = TaskState::Downloading;
                task->filename = task->transfer->output_path().filename().string();
                task->path = task->transfer->output_path().string();
                // From the Transfer's progress rather than from a probe result:
                // the media engine has no probe, and this is the same number the
                // HTTP one would have given.
                task->total = task->transfer->progress().total;
                apply_speed_limit_locked();
            }
            notify({{"type", P::msg::kTaskState}, {"id", task->id},
                    {"state", to_string(TaskState::Downloading)}});
            outcome = task->transfer->run(error);
        }

        {
            std::lock_guard lk(m_mutex);
            // Keep the last numbers before the Download object goes away --
            // list() has to be able to answer about a finished task.
            if (task->transfer) {
                const auto p = task->transfer->progress();
                task->downloaded = p.downloaded;
                if (p.total >= 0) task->total = p.total;
            }
            switch (outcome) {
                case task::Outcome::Completed: task->state = TaskState::Completed; break;
                case task::Outcome::Paused:    task->state = TaskState::Paused; break;
                case task::Outcome::Cancelled: task->state = TaskState::Cancelled; break;
                case task::Outcome::Failed:
                    task->state = TaskState::Failed;
                    task->error = error;
                    break;
            }
            if (!error.empty() && task->state != TaskState::Failed) task->error = error;

            // A paused task keeps its Download so nothing is torn down under a
            // client that is about to resume it; everything else releases the
            // sockets and the file descriptor now rather than at some later
            // remove().
            if (task->state != TaskState::Paused) task->transfer.reset();

            LOG_INFO("task {}: {}{}", task->id, to_string(task->state),
                     task->error.empty() ? "" : " -- " + task->error);
            pump_queue_locked();
            persist_locked();
        }

        json done;
        done["type"] = P::msg::kTaskState;
        done["id"] = task->id;
        done["state"] = to_string(task->state);
        if (!task->error.empty()) done["error"] = task->error;
        notify(done);
    });
}

bool Manager::pause(int id, std::string& error) {
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) {
        error = std::format("no task {}", id);
        return false;
    }
    auto& t = it->second;
    // Refused rather than obeyed. Stopping a push discards it -- there is no
    // request to make again, so the bytes already sent are all there will ever
    // be -- and "paused" would name a state it can never leave. Saying no costs
    // nothing; saying yes costs the download.
    if (t->spec.kind == task::TaskKind::Push && t->running()) {
        error = std::format("task {} is being sent by a client and cannot be paused; "
                            "cancel it instead", id);
        return false;
    }
    if (t->state == TaskState::Queued) {
        // A queued task has no thread to interrupt; pausing it is just taking
        // it out of the running.
        t->state = TaskState::Paused;
        return true;
    }
    if (!t->running()) {
        error = std::format("task {} is {}", id, to_string(t->state));
        return false;
    }
    t->transfer->request_pause();
    return true;
}

bool Manager::resume(int id, std::string& error) {
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) {
        error = std::format("no task {}", id);
        return false;
    }
    auto& t = it->second;
    if (t->running()) return true;   // already going; asking twice is not an error
    if (t->state == TaskState::Completed) {
        error = std::format("task {} already finished", id);
        return false;
    }
    // Back to the queue rather than straight to running: the concurrency limit
    // applies to a resumed download exactly as it does to a new one.
    t->transfer.reset();
    t->state = TaskState::Queued;
    pump_queue_locked();
    return true;
}

bool Manager::cancel(int id, std::string& error) {
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) {
        error = std::format("no task {}", id);
        return false;
    }
    auto& t = it->second;
    if (t->running()) {
        t->transfer->request_cancel();
    } else {
        t->state = TaskState::Cancelled;
        t->transfer.reset();
        pump_queue_locked();
    }
    return true;
}

bool Manager::remove(int id, std::string& error) {
    std::shared_ptr<Task> doomed;
    {
        std::lock_guard lk(m_mutex);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end()) {
            error = std::format("no task {}", id);
            return false;
        }
        if (it->second->running()) {
            error = std::format("task {} is still running -- cancel it first", id);
            return false;
        }
        doomed = it->second;
        m_tasks.erase(it);
        persist_locked();
    }
    // Join outside the lock: the task's own thread takes m_mutex on its way
    // out, so joining while holding it would deadlock.
    if (doomed->thread.joinable()) doomed->thread.join();

    // Every *other* client has to hear about this. The caller learns the task
    // is gone from its own reply; a GUI sitting open beside the browser learns
    // it only here.
    notify({{"type", P::msg::kTaskGone}, {"ids", json::array({id})}});
    return true;
}

std::vector<int> Manager::clear_finished() {
    std::vector<std::shared_ptr<Task>> doomed;
    std::vector<int> removed;
    {
        std::lock_guard lk(m_mutex);
        for (auto it = m_tasks.begin(); it != m_tasks.end();) {
            const TaskState state = it->second->state;
            const bool finished = state == TaskState::Completed ||
                                  state == TaskState::Failed ||
                                  state == TaskState::Cancelled;
            if (!finished) {
                ++it;
                continue;
            }
            removed.push_back(it->first);
            doomed.push_back(it->second);
            it = m_tasks.erase(it);
        }
        // Once, after the whole sweep. Persisting inside the loop would write
        // the state file once per cleared task, and the state file is the thing
        // a crash mid-clear would be read back from.
        if (!removed.empty()) persist_locked();
    }
    // Outside the lock, for the same reason remove() joins outside it: a task
    // thread takes m_mutex on its way out.
    for (auto& task : doomed)
        if (task->thread.joinable()) task->thread.join();
    if (!removed.empty()) {
        LOG_INFO("cleared {} finished task(s)", removed.size());
        // One frame for the sweep rather than one per task: a client redraws a
        // list, and a clear of forty downloads should cost it one redraw.
        notify({{"type", P::msg::kTaskGone}, {"ids", removed}});
    }
    return removed;
}

bool Manager::reveal(int id, std::string& error) {
    std::filesystem::path path;
    bool finished = false;
    {
        std::lock_guard lk(m_mutex);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end()) {
            error = std::format("no task {}", id);
            return false;
        }
        // The daemon's record, not anything the caller sent. A client names a
        // task; only this table says where that task's bytes went.
        path = it->second->path;
        finished = it->second->state == TaskState::Completed;
    }
    if (path.empty()) {
        error = std::format("task {} has no file yet", id);
        return false;
    }

    // A finished download has a definite file, so if it is not there the user
    // moved or deleted it since -- and saying that is a better answer than
    // opening the folder and leaving them to hunt for something that is gone.
    //
    // An unfinished one is genuinely different and must not get this message: a
    // media task has no final file until yt-dlp merges one, so the containing
    // folder is the honest thing to open and the platform half does that.
    std::error_code ec;
    if (finished && !std::filesystem::exists(path, ec)) {
        error = std::format("{} is not there any more", path.string());
        return false;
    }

    // Nothing is awaited: the call returns once the desktop has been asked, and
    // a file manager can take seconds to appear. What it does report is the
    // case the caller can do something about -- the file has been moved or
    // deleted since, so there is nothing to show.
    if (auto shown = plat::reveal_in_file_manager(path); !shown) {
        error = shown.error();
        return false;
    }
    return true;
}

TaskSnapshot Manager::snapshot_locked(const Task& task) const {
    TaskSnapshot s;
    s.id = task.id;
    s.url = task.spec.url;
    s.filename = task.filename;
    s.path = task.path;
    s.state = task.state;
    s.error = task.error;
    s.downloaded = task.downloaded;
    s.total = task.total;
    s.kind = task.spec.kind;
    s.needs_credentials = task.needs_credentials;

    if (task.transfer) {
        const auto p = task.transfer->progress();
        s.downloaded = p.downloaded;
        if (p.total >= 0) s.total = p.total;
        s.rate = p.bytes_per_sec;
        s.connections = p.connections;
        s.segments = p.segments;
        s.retries = p.retries;
    }
    return s;
}

std::vector<TaskSnapshot> Manager::list() const {
    std::lock_guard lk(m_mutex);
    std::vector<TaskSnapshot> out;
    out.reserve(m_tasks.size());
    for (const auto& [id, t] : m_tasks) out.push_back(snapshot_locked(*t));
    return out;
}

bool Manager::snapshot(int id, TaskSnapshot& out) const {
    std::lock_guard lk(m_mutex);
    const auto it = m_tasks.find(id);
    if (it == m_tasks.end()) return false;
    out = snapshot_locked(*it->second);
    return true;
}

int Manager::subscribe(Subscriber sub) {
    std::lock_guard lk(m_mutex);
    const int token = m_next_subscriber++;
    m_subscribers[token] = std::move(sub);
    return token;
}

void Manager::unsubscribe(int token) {
    std::lock_guard lk(m_mutex);
    m_subscribers.erase(token);
}

void Manager::notify(const json& message) {
    // Copy the subscriber list, then call outside the lock. A subscriber writes
    // to a socket, which can block; holding the task mutex across that would
    // stall every download's state change behind one slow client.
    std::vector<Subscriber> subs;
    {
        std::lock_guard lk(m_mutex);
        subs.reserve(m_subscribers.size());
        for (const auto& [token, s] : m_subscribers) subs.push_back(s);
    }
    for (const auto& s : subs) s(message);
}

void Manager::broadcast_loop() {
    while (!m_stopping.load(std::memory_order_relaxed)) {
        {
            std::unique_lock lk(m_mutex);
            m_wake.wait_for(lk, std::chrono::milliseconds(500));
            if (m_stopping.load(std::memory_order_relaxed)) return;
        }

        // Nothing to say and nobody to say it to: the common idle case, and it
        // should cost nothing.
        json active = json::array();
        {
            std::lock_guard lk(m_mutex);
            if (m_subscribers.empty()) continue;
            for (const auto& [id, t] : m_tasks)
                if (t->running()) active.push_back(snapshot_locked(*t).to_progress_json());
        }
        if (active.empty()) continue;

        json message;
        message["type"] = P::msg::kProgress;
        message["tasks"] = std::move(active);
        notify(message);
    }
}

void Manager::shutdown() {
    if (m_stopping.exchange(true)) return;
    m_wake.notify_all();
    if (m_broadcaster.joinable()) m_broadcaster.join();

    // Pause rather than cancel: the user did not abandon these, the machine is
    // going down. Pausing writes the control file, so the next start continues
    // instead of beginning again.
    std::vector<std::shared_ptr<Task>> tasks;
    {
        std::lock_guard lk(m_mutex);
        for (auto& [id, t] : m_tasks) {
            if (t->running() && t->transfer) t->transfer->request_pause();
            tasks.push_back(t);
        }
    }
    for (auto& t : tasks)
        if (t->thread.joinable()) t->thread.join();
}

}  // namespace siphon::daemon
