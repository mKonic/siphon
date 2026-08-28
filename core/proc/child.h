#pragma once
// A child process with its output on pipes, read a line at a time.
//
// Exists because the second kind of task siphon runs is not a socket at all: it
// is yt-dlp, whose progress arrives as lines on stdout and whose failures arrive
// as lines on stderr. Nothing about that is specific to yt-dlp, so the process
// half lives here and the part that knows what the lines *mean* lives in
// task/media_download.
//
// Three things this gets right that a popen() would not:
//
//   - **It stops as a group.** yt-dlp spawns ffmpeg to merge streams, and
//     stopping yt-dlp alone leaves ffmpeg running with the output file open.
//     Taking down the whole group is the only version of "stop" that stops
//     everything: setpgid in the child on Linux, a job object on Windows.
//   - **stdout and stderr stay separate.** Merging them means a progress parser
//     has to survive a warning appearing mid-line, and the failure message a
//     user eventually reads has progress spam in it.
//   - **The child inherits nothing.** siphond holds a listening socket and one
//     fd per connected client; a subprocess that inherited them would keep the
//     socket alive after the daemon exited, and a socket-activated daemon that
//     cannot be restarted because its own child is holding the socket is a very
//     confusing morning.

#include "core/platform/platform.h"

#include <chrono>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace siphon::proc {

struct Command {
    // A bare name is resolved through PATH, a path is used as given. Windows
    // additionally tries the PATHEXT suffixes, which is what makes "yt-dlp"
    // find yt-dlp.exe -- so a caller must not append .exe itself.
    std::string program;
    std::vector<std::string> args;    // argv[1..]; argv[0] is set from program
};

// Where a line came from. The caller almost always wants to treat them
// differently -- one is data, the other is what to put in an error message.
enum class Stream { Out, Err };

class Child {
public:
    ~Child();
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    static std::expected<std::unique_ptr<Child>, std::string> spawn(const Command& cmd);

    // Wait up to `timeout` for output, handing each complete line to `on_line`
    // without its newline. Returns false once both streams have reached EOF,
    // which is how a caller learns the child is finishing.
    //
    // The timeout is what makes pause and cancel responsive: the loop comes back
    // to the caller several times a second whether or not the child said
    // anything, so a stalled download still notices it was asked to stop.
    bool poll_lines(std::chrono::milliseconds timeout,
                    const std::function<void(Stream, std::string_view)>& on_line);

    // Ask the child and everything it spawned to stop, giving it the chance to
    // close its files first. SIGTERM to the process group on Linux.
    //
    // This has to be the polite version: yt-dlp closes its .part file cleanly
    // when asked and a hard kill can leave the fragment state describing bytes
    // that were never written, which then resumes into a corrupt file.
    //
    // Windows has no signals, and the honest note is that it has no *clean*
    // equivalent either -- a console process can be sent CTRL_BREAK_EVENT, and
    // a job object can be terminated, but nothing guarantees the child gets to
    // finish writing. See design/porting-windows.md before choosing.
    void request_stop();

    // Stop it now, for a caller that is going away and cannot wait. Used by the
    // destructor, where the alternative is leaking a process that still holds
    // the output file open.
    void kill_now();

    // Reap. The exit status, or 128+signal for a child that was killed -- the
    // shell's convention, and the one every log reader already knows. Safe to
    // call more than once; the second call returns the same answer.
    int wait();

    // False once wait() has reaped it.
    bool reaped() const { return m_reaped; }

    // Whether `program` can be executed at all, checked before spawning so the
    // failure is "yt-dlp is not installed" rather than a child that exits 127
    // for reasons nobody can see.
    static bool executable_exists(const std::string& program);

private:
    Child() = default;
    // Drains one stream into its line buffer, calling `on_line` per complete
    // line. Returns false at EOF.
    bool drain(plat::Handle& h, std::string& buffer, Stream stream,
               const std::function<void(Stream, std::string_view)>& on_line);

    // Deliberately opaque, and different on each side: a pid and a process
    // group on Linux, a process handle and a job object on Windows. Nothing
    // outside the two implementations may look at it, which is why there is no
    // accessor for it any more -- the one that existed had no callers and would
    // have had no meaning on Windows.
    struct Native;
    std::unique_ptr<Native> m_native;

    plat::Handle m_out = plat::kInvalidHandle;
    plat::Handle m_err = plat::kInvalidHandle;
    std::string m_out_buffer;
    std::string m_err_buffer;
    bool m_reaped = false;
    int m_status = 0;
};

}  // namespace siphon::proc
