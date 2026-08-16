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
//   - **Its own process group.** yt-dlp spawns ffmpeg to merge streams, and a
//     signal sent to yt-dlp alone leaves ffmpeg running with the output file
//     open. Killing the group is the only version of "stop" that stops
//     everything, and setpgid in the child is what makes the group exist.
//   - **stdout and stderr stay separate.** Merging them means a progress parser
//     has to survive a warning appearing mid-line, and the failure message a
//     user eventually reads has progress spam in it.
//   - **The child inherits nothing.** siphond holds a listening socket and one
//     fd per connected client; a subprocess that inherited them would keep the
//     socket alive after the daemon exited, and a socket-activated daemon that
//     cannot be restarted because its own child is holding the socket is a very
//     confusing morning.

#include <chrono>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <sys/types.h>

namespace siphon::proc {

struct Command {
    std::string program;              // resolved through PATH by execvp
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

    // To the whole process group, so a merge helper goes with its parent.
    void signal_group(int sig);

    // Reap. The exit status, or 128+signal for a child that was killed -- the
    // shell's convention, and the one every log reader already knows. Safe to
    // call more than once; the second call returns the same answer.
    int wait();

    // False once wait() has reaped it.
    bool reaped() const { return m_reaped; }
    pid_t pid() const { return m_pid; }

    // Whether `program` can be executed at all, checked before spawning so the
    // failure is "yt-dlp is not installed" rather than a child that exits 127
    // for reasons nobody can see.
    static bool executable_exists(const std::string& program);

private:
    Child() = default;
    // Drains one fd into its line buffer, calling `on_line` per complete line.
    // Returns false at EOF.
    bool drain(int& fd, std::string& buffer, Stream stream,
               const std::function<void(Stream, std::string_view)>& on_line);

    pid_t m_pid = -1;
    int m_out = -1;
    int m_err = -1;
    std::string m_out_buffer;
    std::string m_err_buffer;
    bool m_reaped = false;
    int m_status = 0;
};

}  // namespace siphon::proc
