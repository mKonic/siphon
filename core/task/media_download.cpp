#include "core/task/media_download.h"

#include "core/categories.h"
#include "core/log.h"

#include <charconv>
#include <format>


namespace siphon::task {
namespace {

// yt-dlp prints NA for anything it has not worked out yet -- a size before the
// headers arrive, a speed before the first second. That is a real answer and it
// has to survive as one rather than becoming a zero that a progress bar would
// draw.
constexpr std::string_view kUnknown = "NA";

bool parse_int(std::string_view text, int64_t& out) {
    if (text.empty() || text == kUnknown) { out = -1; return true; }
    // yt-dlp can print a float where an integer is expected (a fragment count
    // scaled to bytes), so parse through a double when from_chars refuses.
    const auto* end = text.data() + text.size();
    auto [p, ec] = std::from_chars(text.data(), end, out);
    if (ec == std::errc() && p == end) return true;

    double as_double = 0;
    auto [dp, dec] = std::from_chars(text.data(), end, as_double);
    if (dec != std::errc() || dp != end) return false;
    out = int64_t(as_double);
    return true;
}

bool parse_double(std::string_view text, double& out) {
    if (text.empty() || text == kUnknown) { out = -1; return true; }
    const auto* end = text.data() + text.size();
    auto [p, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc() && p == end;
}

// The tail of a line after a marker, or nothing when it does not start with one.
// Whatever follows is taken whole rather than split, so a filename containing a
// tab survives.
std::optional<std::string_view> after(std::string_view line, std::string_view marker) {
    if (!line.starts_with(marker)) return std::nullopt;
    return line.substr(marker.size());
}

}  // namespace

bool parse_media_progress(std::string_view line, MediaProgressLine& out) {
    const auto body = after(line, kProgressMarker);
    if (!body) return false;

    // downloaded \t total \t estimate \t speed. Four fields, fixed order,
    // written by a template this process supplied -- so a line with the wrong
    // number of fields is a bug here rather than input to be tolerated.
    std::string_view fields[4];
    std::string_view rest = *body;
    for (int i = 0; i < 4; ++i) {
        const auto tab = rest.find('\t');
        if (i == 3) {
            if (tab != std::string_view::npos) return false;
            fields[i] = rest;
            break;
        }
        if (tab == std::string_view::npos) return false;
        fields[i] = rest.substr(0, tab);
        rest.remove_prefix(tab + 1);
    }

    int64_t downloaded = -1, total = -1, estimate = -1;
    double speed = -1;
    if (!parse_int(fields[0], downloaded)) return false;
    if (!parse_int(fields[1], total)) return false;
    if (!parse_int(fields[2], estimate)) return false;
    if (!parse_double(fields[3], speed)) return false;

    out.downloaded = downloaded;
    // A live stream or a fragmented download has no Content-Length, and the
    // estimate is the only size anyone is going to get. Preferring the exact one
    // when it exists means a progress bar is right when it can be and moving
    // when it cannot.
    out.total = total >= 0 ? total : estimate;
    out.speed = speed;
    return true;
}

proc::Command media_command(const DownloadSpec& spec) {
    proc::Command cmd;
    cmd.program = spec.media_program.empty() ? "yt-dlp" : spec.media_program;

    cmd.args = {
        // One line per update. Without this yt-dlp redraws in place with \r and
        // the "progress" is one line that never ends.
        "--newline",
        "--no-colors",
        // A playlist URL would otherwise become N downloads under one row that
        // nobody can pause individually.
        "--no-playlist",
        // Resume is the whole reason pause can work: a polite stop leaves a .part and
        // the next run picks it up.
        "--continue",
        // --print implies --simulate, which would make this a very fast download
        // of nothing at all.
        "--no-simulate",
        "--progress",
        "--progress-template",
        std::string("download:") + kProgressMarker +
            "%(progress.downloaded_bytes)s\t%(progress.total_bytes)s\t"
            "%(progress.total_bytes_estimate)s\t%(progress.speed)s",
        // The name before the download, so a row has something to show while it
        // runs; the path after post-processing, because merging streams or
        // extracting audio changes the extension and therefore the name.
        "--print", std::string("before_dl:") + kNameMarker + "%(filename)s",
        "--print", std::string("after_move:") + kFileMarker + "%(filepath)s",
    };

    if (!spec.save_dir.empty()) {
        cmd.args.push_back("--paths");
        cmd.args.push_back("home:" + spec.save_dir.string());
    }
    if (!spec.filename.empty()) {
        // An explicit name is an output template with no fields in it. The
        // extension still comes from yt-dlp, which is the half that knows what
        // container the file ended up in.
        cmd.args.push_back("--output");
        cmd.args.push_back(spec.filename + ".%(ext)s");
    }
    if (spec.max_rate > 0) {
        cmd.args.push_back("--limit-rate");
        cmd.args.push_back(std::to_string(spec.max_rate));
    }
    if (!spec.media_format.empty()) {
        cmd.args.push_back("--format");
        cmd.args.push_back(spec.media_format);
    }
    // Captured browser headers work here too -- a members-only video needs the
    // same session a members-only file does.
    for (const auto& header : spec.context.headers) {
        cmd.args.push_back("--add-header");
        // yt-dlp wants NAME:VALUE with no space after the colon; the captured
        // form is "Name: value", which it would take literally.
        const auto colon = header.find(':');
        if (colon == std::string::npos) { cmd.args.pop_back(); continue; }
        auto value = std::string_view(header).substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        cmd.args.push_back(header.substr(0, colon) + ":" + std::string(value));
    }
    if (!spec.context.cookie_file.empty()) {
        cmd.args.push_back("--cookies");
        cmd.args.push_back(spec.context.cookie_file);
    }

    // Everything after this is a URL, so a link that starts with a dash cannot
    // become an option.
    cmd.args.push_back("--");
    cmd.args.push_back(spec.url);
    return cmd;
}

std::filesystem::path MediaDownload::resolve(std::string_view reported) const {
    // yt-dlp normally prints a path with the --paths directory already on it,
    // but not always: an older one, or a template without a directory in it,
    // prints a bare name that is relative to *its* working directory -- which is
    // the daemon's, not the download's. Deleting a partial or reporting a
    // finished file at the wrong path is a silent and confusing failure, and
    // operator/ leaves an already-absolute path alone, so this costs nothing in
    // the ordinary case.
    const std::filesystem::path path{reported};
    if (path.is_absolute() || m_spec.save_dir.empty()) return path;
    return m_spec.save_dir / path;
}

MediaDownload::MediaDownload(DownloadSpec spec) : m_spec(std::move(spec)) {}

MediaDownload::~MediaDownload() = default;

void MediaDownload::set_max_rate(int64_t bytes_per_sec) {
    // Only meaningful before the child exists; after that it is a number yt-dlp
    // was started with. Recorded anyway so a resume picks up the current limit.
    m_spec.max_rate = std::max<int64_t>(0, bytes_per_sec);
}

std::expected<void, std::string> MediaDownload::prepare() {
    const std::string program =
        m_spec.media_program.empty() ? "yt-dlp" : m_spec.media_program;
    if (!proc::Child::executable_exists(program)) {
        // Named rather than described: "yt-dlp is not installed" is something a
        // user can act on, and a 127 from a subprocess is not.
        return std::unexpected(std::format(
            "{} is not installed or is not on PATH -- media downloads need it",
            program));
    }

    if (!m_spec.save_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(m_spec.save_dir, ec);
        if (ec)
            return std::unexpected(std::format("cannot create {}: {}",
                                               m_spec.save_dir.string(), ec.message()));
    }
    return {};
}

void MediaDownload::on_line(proc::Stream stream, std::string_view line) {
    if (stream == proc::Stream::Err) {
        std::lock_guard lk(m_stderr_mutex);
        m_stderr.push_back(std::string(line));
        // The last twenty lines. A yt-dlp that is failing repeatedly produces
        // thousands and only the end of it says why.
        if (m_stderr.size() > 20) m_stderr.pop_front();
        return;
    }

    if (MediaProgressLine progress; parse_media_progress(line, progress)) {
        if (progress.downloaded >= 0)
            m_downloaded.store(progress.downloaded, std::memory_order_relaxed);
        if (progress.total >= 0) m_total.store(progress.total, std::memory_order_relaxed);
        m_rate.store(progress.speed >= 0 ? progress.speed : 0, std::memory_order_relaxed);
        return;
    }

    if (const auto name = after(line, kNameMarker)) {
        m_planned_path = resolve(*name);
        // Show something now. after_move will replace it with the real path,
        // and until then a row with the planned name beats one that says
        // "(resolving…)" for the length of a video.
        if (m_output_path.empty()) m_output_path = m_planned_path;
        return;
    }
    if (const auto path = after(line, kFileMarker)) {
        m_output_path = resolve(*path);
        return;
    }

    // Anything else on stdout is yt-dlp talking to a person. Useful at debug
    // level and noise at any other.
    LOG_DEBUG("yt-dlp: {}", line);
}

Outcome MediaDownload::run(std::string& error) {
    auto child = proc::Child::spawn(media_command(m_spec));
    if (!child) {
        error = child.error();
        return Outcome::Failed;
    }
    m_child = std::move(*child);
    m_running.store(true, std::memory_order_relaxed);

    bool asked_to_stop = false;
    bool cancelling = false;
    auto handler = [this](proc::Stream s, std::string_view l) { on_line(s, l); };

    for (;;) {
        // A quarter second is short enough that a pause feels immediate and long
        // enough that a quiet download costs four wakeups a second.
        const bool alive = m_child->poll_lines(std::chrono::milliseconds(250), handler);

        if (!asked_to_stop) {
            const bool cancel = m_cancel.load(std::memory_order_relaxed);
            const bool pause = m_pause.load(std::memory_order_relaxed);
            if (cancel || pause) {
                asked_to_stop = true;
                cancelling = cancel;
                // The polite stop, not a kill: yt-dlp closes the .part file
                // cleanly when asked, and killing it can leave the fragment
                // state describing bytes that were never written -- which
                // resumes into a corrupt file.
                m_child->request_stop();
            }
        }
        if (!alive) break;
    }

    const int status = m_child->wait();
    m_running.store(false, std::memory_order_relaxed);
    m_rate.store(0, std::memory_order_relaxed);

    if (asked_to_stop) {
        if (cancelling) {
            remove_partials();
            return Outcome::Cancelled;
        }
        return Outcome::Paused;
    }

    if (status != 0) {
        error = failure_reason(status);
        return Outcome::Failed;
    }

    // A yt-dlp that exits 0 without ever printing after_move downloaded nothing
    // -- most often because the file was already there. Treat the planned path
    // as the answer rather than reporting success about a file with no name.
    if (m_output_path.empty()) m_output_path = m_planned_path;
    if (m_output_path.empty()) {
        error = "yt-dlp finished without naming a file";
        return Outcome::Failed;
    }

    file_by_category();
    // The size is only known now for a fragmented download: the sum of the
    // fragments is not the size of the merged file.
    std::error_code ec;
    const auto size = std::filesystem::file_size(m_output_path, ec);
    if (!ec) {
        m_total.store(int64_t(size), std::memory_order_relaxed);
        m_downloaded.store(int64_t(size), std::memory_order_relaxed);
    }
    return Outcome::Completed;
}

void MediaDownload::file_by_category() {
    if (!m_spec.sort_by_type || m_spec.save_dir.empty() || m_output_path.empty()) return;

    const auto folder =
        m_spec.rules.category_dir(m_spec.rules.category_of(m_output_path.filename().string()));
    if (folder.empty()) return;

    const auto directory = m_spec.save_dir / folder;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        LOG_WARN("cannot create {}: {} -- leaving {} where it is", directory.string(),
                 ec.message(), m_output_path.string());
        return;
    }

    const auto destination = directory / m_output_path.filename();
    if (destination == m_output_path) return;
    std::filesystem::rename(m_output_path, destination, ec);
    if (ec) {
        // Not fatal, and deliberately not retried as a copy. A file in the base
        // directory is a file; a download that failed because a rename did is a
        // bug report.
        LOG_WARN("cannot move {} into {}: {}", m_output_path.string(), folder,
                 ec.message());
        return;
    }
    m_output_path = destination;
}

void MediaDownload::remove_partials() {
    // yt-dlp leaves the partial beside the target plus a .ytdl holding the
    // fragment state. Both have to go, or the next download of the same URL
    // resumes into bytes the user threw away.
    const auto base = m_planned_path.empty() ? m_output_path : m_planned_path;
    if (base.empty()) return;

    std::error_code ec;
    for (const auto& suffix : {"", ".part", ".ytdl", ".part-Frag0"})
        std::filesystem::remove(std::filesystem::path(base.string() + suffix), ec);
}

std::string MediaDownload::failure_reason(int status) const {
    std::lock_guard lk(m_stderr_mutex);
    // yt-dlp prefixes its own diagnoses with ERROR:, and the last one is the one
    // that stopped it. Everything else on stderr is warnings about formats.
    for (auto it = m_stderr.rbegin(); it != m_stderr.rend(); ++it)
        if (it->starts_with("ERROR:")) return *it;
    if (!m_stderr.empty()) return m_stderr.back();

    if (status == 127)
        return "yt-dlp could not be executed";
    return std::format("yt-dlp exited with status {}", status);
}

Progress MediaDownload::progress() const {
    Progress p;
    p.downloaded = m_downloaded.load(std::memory_order_relaxed);
    p.total = m_total.load(std::memory_order_relaxed);
    p.bytes_per_sec = m_rate.load(std::memory_order_relaxed);
    // One "connection" while the child is up. yt-dlp may well be using several,
    // but this daemon does not know how many and inventing a number would be
    // worse than reporting the one thing it is sure of.
    p.connections = m_running.load(std::memory_order_relaxed) ? 1 : 0;
    p.segments = 0;
    return p;
}

}  // namespace siphon::task
