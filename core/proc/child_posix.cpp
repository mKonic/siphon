// The Linux half of core/proc/child.h: fork/exec, pipes, a process group.

#include "core/proc/child.h"

#include "core/log.h"

#include <cerrno>
#include <cstring>
#include <format>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace siphon::proc {

// A pid, and the process group is the same number -- spawn() puts the child in
// a group of its own so a stop reaches yt-dlp's ffmpeg too.
struct Child::Native {
    pid_t pid = -1;
};

namespace {

// Everything between fork() and execvp() runs in a process that shares this
// one's memory but none of its threads, so only async-signal-safe calls are
// allowed in here. No allocation, no logging, no std::string.
[[noreturn]] void child_side(int out_write, int err_write, char* const* argv) {
    // A group of its own, so signalling the group reaches yt-dlp's ffmpeg too.
    ::setpgid(0, 0);

    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::dup2(out_write, STDOUT_FILENO);
    ::dup2(err_write, STDERR_FILENO);

    // Nothing above stderr comes along. siphond's listening socket is in here
    // otherwise, and a child holding it outlives the daemon that was activated
    // on it.
#if defined(__linux__)
    ::close_range(STDERR_FILENO + 1, ~0U, 0);
#else
    for (int fd = STDERR_FILENO + 1; fd < 4096; ++fd) ::close(fd);
#endif

    ::execvp(argv[0], argv);
    // Only reachable when exec failed. 127 is the shell's "command not found",
    // which is what this almost always is.
    ::_exit(127);
}

}  // namespace

bool Child::executable_exists(const std::string& program) {
    if (program.empty()) return false;
    // A path is checked directly; a bare name is looked up the way execvp will.
    if (program.find('/') != std::string::npos)
        return ::access(program.c_str(), X_OK) == 0;

    const char* path = std::getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";

    std::string_view rest(path);
    while (!rest.empty()) {
        const auto colon = rest.find(':');
        const auto dir = rest.substr(0, colon);
        // An empty entry in PATH means the current directory, which is a
        // convention worth honouring but never worth inventing.
        if (!dir.empty()) {
            const std::string candidate = std::string(dir) + "/" + program;
            if (::access(candidate.c_str(), X_OK) == 0) return true;
        }
        if (colon == std::string_view::npos) break;
        rest.remove_prefix(colon + 1);
    }
    return false;
}

std::expected<std::unique_ptr<Child>, std::string> Child::spawn(const Command& cmd) {
    if (cmd.program.empty()) return std::unexpected("no program to run");

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    // O_CLOEXEC on both ends: the child dup2's the ends it wants, and dup2
    // clears the flag on the copy, so the pipe survives exec exactly where it
    // was put and nowhere else.
    if (::pipe2(out_pipe, O_CLOEXEC) != 0)
        return std::unexpected(std::format("pipe: {}", std::strerror(errno)));
    if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return std::unexpected(std::format("pipe: {}", std::strerror(errno)));
    }

    // argv has to be built before the fork: allocating after it is not
    // async-signal-safe, and this process has other threads.
    std::vector<std::string> owned;
    owned.reserve(cmd.args.size() + 1);
    owned.push_back(cmd.program);
    for (const auto& a : cmd.args) owned.push_back(a);

    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (auto& s : owned) argv.push_back(s.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const auto why = std::format("fork: {}", std::strerror(errno));
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        ::close(err_pipe[0]); ::close(err_pipe[1]);
        return std::unexpected(why);
    }
    if (pid == 0) child_side(out_pipe[1], err_pipe[1], argv.data());

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    // Non-blocking on this side only. poll() says a pipe is readable without
    // saying how much is there, so a drain loop reading until EAGAIN is the only
    // one that cannot block on a child that wrote exactly a buffer's worth. The
    // child's ends stay blocking, which is what every program expects of its own
    // stdout.
    for (int fd : {out_pipe[0], err_pipe[0]})
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

    // Also set the group from this side. Which of the two setpgid calls wins is
    // a race, and both setting it is the documented way to make sure the group
    // exists before anyone signals it.
    ::setpgid(pid, pid);

    std::unique_ptr<Child> child(new Child);
    child->m_native = std::make_unique<Native>();
    child->m_native->pid = pid;
    child->m_out = out_pipe[0];
    child->m_err = err_pipe[0];
    return child;
}

Child::~Child() {
    plat::close_handle(m_out);
    plat::close_handle(m_err);
    if (m_native && m_native->pid > 0 && !m_reaped) {
        // Nobody is left to read its output or hear how it ended. Leaving it
        // would leak a process holding the output file open.
        kill_now();
        wait();
    }
}

bool Child::drain(plat::Handle& fd, std::string& buffer, Stream stream,
                  const std::function<void(Stream, std::string_view)>& on_line) {
    if (fd < 0) return false;

    char chunk[4096];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            buffer.append(chunk, size_t(n));
            size_t start = 0;
            for (;;) {
                const auto nl = buffer.find_first_of("\n\r", start);
                if (nl == std::string::npos) break;
                // \r as well as \n: yt-dlp draws its progress bar by returning
                // to the start of the line, and without --newline every update
                // would otherwise arrive as one line that never ends.
                if (nl > start) on_line(stream, std::string_view(buffer).substr(start, nl - start));
                start = nl + 1;
            }
            buffer.erase(0, start);
            // A line longer than any real output means the far end is not
            // producing lines at all. Drop it rather than grow without bound.
            if (buffer.size() > (1u << 20)) buffer.clear();
            continue;   // the fd is non-blocking; EAGAIN is what ends this loop
        }
        if (n == 0) {
            // EOF. Whatever is left has no newline after it but is still a line.
            if (!buffer.empty()) {
                on_line(stream, buffer);
                buffer.clear();
            }
            ::close(fd);
            fd = -1;
            return false;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        ::close(fd);
        fd = -1;
        return false;
    }
}

bool Child::poll_lines(std::chrono::milliseconds timeout,
                       const std::function<void(Stream, std::string_view)>& on_line) {
    if (m_out < 0 && m_err < 0) return false;

    struct pollfd fds[2];
    int count = 0;
    const int out_slot = m_out >= 0 ? count++ : -1;
    if (out_slot >= 0) { fds[out_slot].fd = m_out; fds[out_slot].events = POLLIN; }
    const int err_slot = m_err >= 0 ? count++ : -1;
    if (err_slot >= 0) { fds[err_slot].fd = m_err; fds[err_slot].events = POLLIN; }

    const int ready = ::poll(fds, nfds_t(count), int(timeout.count()));
    if (ready < 0) return errno == EINTR;   // interrupted, not finished
    if (ready == 0) return true;            // quiet, but still going

    // revents rather than POLLIN specifically: a pipe whose writer has gone
    // reports POLLHUP with no POLLIN, and skipping it would spin here forever
    // instead of reading the EOF that ends the loop.
    if (out_slot >= 0 && fds[out_slot].revents) drain(m_out, m_out_buffer, Stream::Out, on_line);
    if (err_slot >= 0 && fds[err_slot].revents) drain(m_err, m_err_buffer, Stream::Err, on_line);
    return m_out >= 0 || m_err >= 0;
}

namespace {

void signal_group(pid_t pid, int sig) {
    // Negative pid is the group. If the group somehow does not exist, fall back
    // to the process itself rather than doing nothing.
    if (::kill(-pid, sig) != 0 && errno == ESRCH) ::kill(pid, sig);
}

}  // namespace

void Child::request_stop() {
    if (!m_native || m_native->pid <= 0 || m_reaped) return;
    signal_group(m_native->pid, SIGTERM);
}

void Child::kill_now() {
    if (!m_native || m_native->pid <= 0 || m_reaped) return;
    signal_group(m_native->pid, SIGKILL);
}

int Child::wait() {
    if (m_reaped) return m_status;
    if (!m_native || m_native->pid <= 0) return -1;

    int raw = 0;
    while (::waitpid(m_native->pid, &raw, 0) < 0) {
        if (errno == EINTR) continue;
        m_reaped = true;
        m_status = -1;
        return m_status;
    }
    m_reaped = true;
    m_status = WIFEXITED(raw) ? WEXITSTATUS(raw)
             : WIFSIGNALED(raw) ? 128 + WTERMSIG(raw)
                                : -1;
    return m_status;
}

}  // namespace siphon::proc
