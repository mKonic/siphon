#pragma once
// The second kind of task: a yt-dlp subprocess, driven and watched.
//
// A media site's download is not a file at a URL. It is a page that names a
// manifest that names segments, in a shape that changes whenever the site feels
// like it, and keeping up with that is a full-time job somebody else is already
// doing very well. So siphon does not reimplement it -- it runs yt-dlp and makes
// it look like every other task in the list.
//
// Which means this class shares almost nothing with Download. There is no
// segment map, no output file it opened, no rate it measures: yt-dlp owns all of
// that. What is here is the part that makes a subprocess behave like a task --
// progress that a progress bar can use, a pause that leaves the download
// resumable, and a failure that reads like a sentence.
//
// Three decisions worth keeping:
//
//   - **Machine-readable progress, not the human line.** yt-dlp's default output
//     is a progress bar drawn for a person, and parsing it means a regex against
//     a format that is allowed to change. `--progress-template` puts exactly the
//     fields this wants on stdout in exactly the order it asked for, and
//     `--print after_move:` does the same for the final path -- which is the
//     only reliable way to learn it, because the name comes out of a title
//     template inside yt-dlp and post-processing can change it again afterwards.
//   - **One task is one file.** `--no-playlist`, always. A playlist URL that
//     quietly became forty downloads under one row would be forty downloads
//     nobody can pause individually, and the task table is the shape the whole
//     daemon is built around.
//   - **The category folder is applied afterwards.** The kind of a file cannot
//     be known before yt-dlp has decided both the container and the name, so the
//     file is downloaded where it was headed and then renamed into place. A
//     rename inside one filesystem costs nothing, which is the only reason this
//     is acceptable here and not in the HTTP engine.

#include "core/proc/child.h"
#include "core/task/download.h"

#include <atomic>
#include <deque>
#include <mutex>

namespace siphon::task {

// Parsed from one `siphon-progress` line. Exposed for its own sake because the
// parser is the part most likely to be wrong and the part cheapest to test.
struct MediaProgressLine {
    int64_t downloaded = -1;
    int64_t total = -1;
    double speed = -1;
};

// The marker each template line starts with. Not a format anyone else emits, so
// a warning that happens to look like progress cannot be mistaken for it.
inline constexpr const char* kProgressMarker = "siphon-progress\t";
inline constexpr const char* kNameMarker     = "siphon-name\t";
inline constexpr const char* kFileMarker     = "siphon-file\t";

// False when the line was not one of ours. `NA` -- which is what yt-dlp prints
// for a size it does not know yet -- parses to -1 rather than to a failure.
bool parse_media_progress(std::string_view line, MediaProgressLine& out);

// The command line, built where it can be inspected without running anything.
proc::Command media_command(const DownloadSpec& spec);

class MediaDownload : public Transfer {
public:
    explicit MediaDownload(DownloadSpec spec);
    ~MediaDownload() override;

    // Checks that the program exists and that the directory can be written.
    // Deliberately does not touch the network: everything that can be learned
    // about a media URL requires the request that run() is going to make anyway,
    // and probing twice means being rate-limited twice.
    std::expected<void, std::string> prepare() override;

    Outcome run(std::string& error) override;

    // Applied at spawn only. yt-dlp's --limit-rate is fixed for the life of the
    // process, so a limit that changed mid-download could only be honoured by
    // restarting it -- which would throw away a fragment to obey a number.
    void set_max_rate(int64_t bytes_per_sec) override;

    void request_pause() override { m_pause.store(true, std::memory_order_relaxed); }
    void request_cancel() override { m_cancel.store(true, std::memory_order_relaxed); }

    Progress progress() const override;

    // Nothing to write. yt-dlp keeps its own resume state in the `.part` and
    // `.ytdl` files beside the output, and a second control file next to those
    // would be a second opinion about the same download.
    void save_state() override {}

    const std::filesystem::path& output_path() const override { return m_output_path; }

private:
    void on_line(proc::Stream stream, std::string_view line);
    // A path yt-dlp printed, made absolute against the download's directory. It
    // usually already is; when it is not, it is relative to the daemon's working
    // directory rather than the download's, which is nowhere anyone wants.
    std::filesystem::path resolve(std::string_view reported) const;
    // Move the finished file into its category folder. Reports what went wrong
    // rather than failing the task: a download in the wrong folder is a
    // download.
    void file_by_category();
    // Everything yt-dlp leaves behind for a download it was going to resume.
    void remove_partials();
    // The most useful thing said on stderr, for the failure message.
    std::string failure_reason(int status) const;

    DownloadSpec m_spec;
    std::unique_ptr<proc::Child> m_child;

    std::filesystem::path m_output_path;
    // Where yt-dlp said it was going, before post-processing. The only handle on
    // the partial files if the task is cancelled before it finishes.
    std::filesystem::path m_planned_path;

    std::atomic<bool> m_pause{false};
    std::atomic<bool> m_cancel{false};
    std::atomic<int64_t> m_downloaded{0};
    std::atomic<int64_t> m_total{-1};
    std::atomic<double> m_rate{0};
    std::atomic<bool> m_running{false};

    // Bounded: a failing yt-dlp can produce a great deal of stderr and none of
    // it is worth keeping once it has scrolled past.
    mutable std::mutex m_stderr_mutex;
    std::deque<std::string> m_stderr;
};

}  // namespace siphon::task
