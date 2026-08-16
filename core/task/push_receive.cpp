#include "core/task/push_receive.h"

#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <system_error>

namespace siphon::task {

namespace {

// Only the types a page actually hands out this way. A full MIME table would be
// a thousand lines to improve the name of a file the user is about to see
// anyway, and an unknown type produces no extension rather than a wrong one.
struct TypeExtension {
    std::string_view type;
    std::string_view ext;
};
constexpr TypeExtension kTypes[] = {
    {"application/pdf", "pdf"},        {"application/json", "json"},
    {"application/zip", "zip"},        {"application/gzip", "gz"},
    {"application/x-tar", "tar"},      {"application/octet-stream", "bin"},
    {"application/wasm", "wasm"},      {"application/xml", "xml"},
    {"text/plain", "txt"},             {"text/html", "html"},
    {"text/css", "css"},               {"text/csv", "csv"},
    {"text/markdown", "md"},           {"text/calendar", "ics"},
    {"text/javascript", "js"},         {"application/javascript", "js"},
    {"image/png", "png"},              {"image/jpeg", "jpg"},
    {"image/gif", "gif"},              {"image/webp", "webp"},
    {"image/svg+xml", "svg"},          {"image/avif", "avif"},
    {"image/bmp", "bmp"},              {"image/x-icon", "ico"},
    {"audio/mpeg", "mp3"},             {"audio/ogg", "ogg"},
    {"audio/wav", "wav"},              {"audio/webm", "weba"},
    {"audio/flac", "flac"},            {"audio/mp4", "m4a"},
    {"video/mp4", "mp4"},              {"video/webm", "webm"},
    {"video/quicktime", "mov"},        {"video/x-matroska", "mkv"},
};

}  // namespace

std::string extension_for_content_type(std::string_view content_type) {
    // "text/plain; charset=utf-8" -- the parameters say nothing about the file.
    if (const auto semi = content_type.find(';'); semi != std::string_view::npos)
        content_type = content_type.substr(0, semi);
    while (!content_type.empty() && content_type.back() == ' ')
        content_type.remove_suffix(1);

    std::string lowered(content_type);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });

    for (const auto& [type, ext] : kTypes)
        if (lowered == type) return std::string(ext);

    // A type this table does not know, but whose subtype is already a plausible
    // extension: image/heic, font/woff2, application/x-7z-compressed all end in
    // something more useful than nothing. Only when it is short and alphanumeric,
    // so "vnd.openxmlformats-officedocument..." does not become a filename.
    const auto slash = lowered.find('/');
    if (slash != std::string::npos && slash + 1 < lowered.size()) {
        std::string sub = lowered.substr(slash + 1);
        if (const auto plus = sub.find('+'); plus != std::string::npos)
            sub = sub.substr(plus + 1);
        if (sub.starts_with("x-")) sub = sub.substr(2);
        const bool plain = !sub.empty() && sub.size() <= 5 &&
                           std::all_of(sub.begin(), sub.end(), [](unsigned char c) {
                               return std::isalnum(c);
                           });
        if (plain) return sub;
    }
    return {};
}

PushReceive::PushReceive(DownloadSpec spec) : m_spec(std::move(spec)) {}

PushReceive::~PushReceive() = default;

std::expected<void, std::string> PushReceive::prepare() {
    // Whatever the client managed to work out, then the content type, then a
    // constant. A blob URL's last path component is a UUID, which is worse than
    // "download" because it looks like it means something.
    std::string name = m_spec.filename;
    if (name.empty()) {
        const auto ext = extension_for_content_type(m_spec.content_type);
        name = ext.empty() ? "download" : "download." + ext;
    }

    std::filesystem::path directory = m_spec.save_dir;
    if (m_spec.sort_by_type && !directory.empty()) {
        const auto folder = m_spec.rules.category_dir(m_spec.rules.category_of(name));
        if (!folder.empty()) {
            directory /= folder;
            std::error_code ec;
            std::filesystem::create_directories(directory, ec);
            if (ec) {
                LOG_WARN("cannot create {}: {} -- saving to {} instead",
                         directory.string(), ec.message(), m_spec.save_dir.string());
                directory = m_spec.save_dir;
            }
        }
    }

    // Never resumed, so never reused: unlike an HTTP task there is no control
    // file to say a partial belongs to this transfer, and overwriting a file
    // that happens to share the name would be silent data loss.
    m_output_path = unique_path(directory.empty() ? std::filesystem::path(name)
                                                  : directory / name);

    // A declared size lets the file be preallocated and a progress bar be drawn;
    // -1 is honest about a blob whose size the page did not say.
    m_total.store(m_spec.push_size, std::memory_order_relaxed);
    if (auto r = m_file.open(m_output_path, m_spec.push_size, false); !r)
        return std::unexpected(r.error());
    return {};
}

bool PushReceive::push(std::vector<uint8_t> bytes, std::string& error) {
    std::lock_guard lk(m_mutex);
    if (!m_accepting.load(std::memory_order_relaxed)) {
        error = m_abandoned.empty() ? "that task is no longer accepting bytes"
                                    : m_abandoned;
        return false;
    }
    if (m_final) {
        error = "that task was already told the bytes had finished";
        return false;
    }
    m_queue.push_back(std::move(bytes));
    m_wake.notify_all();
    return true;
}

void PushReceive::finish() {
    std::lock_guard lk(m_mutex);
    m_final = true;
    m_wake.notify_all();
}

void PushReceive::abandon(std::string reason) {
    std::lock_guard lk(m_mutex);
    if (m_abandoned.empty()) m_abandoned = std::move(reason);
    m_accepting.store(false, std::memory_order_relaxed);
    m_wake.notify_all();
}

void PushReceive::request_pause() {
    // The manager refuses a pause on a push before it gets here, because there
    // is no state to pause *into*: the bytes come from a page, and a page that
    // has moved on is not going to be asked again. Should one arrive anyway --
    // a daemon shutting down, say -- it is treated as a stop rather than
    // silently ignored, so nothing is left believing a transfer is still live.
    m_pause.store(true, std::memory_order_relaxed);
    abandon("stopped before the client finished sending");
}

void PushReceive::request_cancel() {
    m_cancel.store(true, std::memory_order_relaxed);
    abandon("cancelled");
}

Outcome PushReceive::run(std::string& error) {
    if (!m_file.is_open()) {
        error = "prepare() was not called";
        return Outcome::Failed;
    }

    auto last_progress = std::chrono::steady_clock::now();
    auto last_tick = last_progress;
    int64_t last_bytes = 0;
    Outcome outcome = Outcome::Failed;

    for (;;) {
        std::vector<uint8_t> chunk;
        bool done = false;
        {
            std::unique_lock lk(m_mutex);
            // The timeout is what makes a closed tab a failure rather than a
            // task that stays "downloading" until the daemon restarts.
            m_wake.wait_for(lk, std::chrono::milliseconds(200), [this] {
                return !m_queue.empty() || m_final ||
                       !m_accepting.load(std::memory_order_relaxed);
            });

            if (!m_queue.empty()) {
                chunk = std::move(m_queue.front());
                m_queue.pop_front();
            } else if (m_final) {
                done = true;
            } else if (!m_accepting.load(std::memory_order_relaxed)) {
                error = m_abandoned;
                break;
            }
        }

        if (done) {
            outcome = Outcome::Completed;
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        if (!chunk.empty()) {
            const int64_t at = m_written.load(std::memory_order_relaxed);
            if (auto r = m_file.write_at(at, chunk.data(), chunk.size()); !r) {
                error = r.error();
                break;
            }
            m_written.fetch_add((int64_t)chunk.size(), std::memory_order_relaxed);
            last_progress = now;
        } else if (std::chrono::duration_cast<std::chrono::seconds>(now - last_progress)
                       .count() >= kIdleTimeoutSeconds) {
            error = std::format("the client stopped sending after {} bytes",
                                m_written.load(std::memory_order_relaxed));
            break;
        }

        const double secs = std::chrono::duration<double>(now - last_tick).count();
        if (secs >= 0.5) {
            const int64_t bytes = m_written.load(std::memory_order_relaxed);
            m_rate.store(double(bytes - last_bytes) / secs, std::memory_order_relaxed);
            last_bytes = bytes;
            last_tick = now;
        }
    }

    m_accepting.store(false, std::memory_order_relaxed);
    m_rate.store(0, std::memory_order_relaxed);
    const int64_t written = m_written.load(std::memory_order_relaxed);

    if (outcome == Outcome::Completed) {
        // The declared size was a claim; this is what arrived. Truncating to it
        // matters because open() preallocated, so a short stream would otherwise
        // leave a file padded with zeroes that looks complete.
        m_total.store(written, std::memory_order_relaxed);
        if (auto r = m_file.truncate(written); !r) {
            error = r.error();
            outcome = Outcome::Failed;
        }
    }

    m_file.sync();
    m_file.close();

    if (outcome != Outcome::Completed) {
        // Nothing here can be resumed, so a partial file is only litter -- and a
        // file the user can open that is missing its second half is worse than
        // no file at all.
        std::error_code ec;
        std::filesystem::remove(m_output_path, ec);
        if (m_cancel.load(std::memory_order_relaxed)) return Outcome::Cancelled;
        if (error.empty()) error = "the bytes never arrived";
        return Outcome::Failed;
    }
    return Outcome::Completed;
}

Progress PushReceive::progress() const {
    Progress p;
    p.downloaded = m_written.load(std::memory_order_relaxed);
    p.total = m_total.load(std::memory_order_relaxed);
    p.bytes_per_sec = m_rate.load(std::memory_order_relaxed);
    // One "connection" -- the client's -- while it is still willing to take
    // bytes. There is no network here to count.
    p.connections = m_accepting.load(std::memory_order_relaxed) ? 1 : 0;
    p.segments = 0;
    return p;
}

}  // namespace siphon::task
