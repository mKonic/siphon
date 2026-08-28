// The Linux half of core/platform/platform.h. See that header for the contract
// and design/porting-windows.md for how the two halves are kept in step.

#include "core/platform/platform.h"

#include "core/log.h"

#include <csignal>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>

#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace siphon::plat {
namespace {

// $HOME, or "." rather than an empty path: a relative fallback puts a stray
// directory in the working directory, which is visible and fixable. An empty
// one silently produces paths that begin with "/".
std::filesystem::path home() {
    const char* h = std::getenv("HOME");
    return h && *h ? std::filesystem::path(h) : std::filesystem::path(".");
}

}  // namespace

void close_handle(Handle h) {
    if (h >= 0) ::close(h);
}

std::string user_tag() { return std::to_string(::getuid()); }

unsigned long process_id() { return (unsigned long)::getpid(); }

Handle stdin_handle() { return STDIN_FILENO; }
Handle stdout_handle() { return STDOUT_FILENO; }

void ignore_broken_pipe() { std::signal(SIGPIPE, SIG_IGN); }

std::filesystem::path executable_dir() {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
    return self.parent_path();
}

std::filesystem::path state_dir() {
    if (const char* s = std::getenv("XDG_STATE_HOME"); s && *s)
        return std::filesystem::path(s) / "siphon";
    return home() / ".local/state/siphon";
}

std::filesystem::path runtime_dir() {
    // A tmpfs only this user can enter and wiped at logout -- the right place
    // for a file full of session cookies. /tmp is the fallback and is
    // world-writable, so create_private_dir is what has to hold there.
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt)
        return std::filesystem::path(rt) / std::format("siphon-{}", user_tag());
    return std::filesystem::path("/tmp") / std::format("siphon-{}", user_tag());
}

std::filesystem::path downloads_dir() { return home() / "Downloads"; }

std::expected<void, std::string> create_private_dir(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return std::unexpected(std::format("cannot create {}: {}", dir.string(),
                                           ec.message()));
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    if (ec)
        return std::unexpected(std::format("cannot restrict {}: {}", dir.string(),
                                           ec.message()));
    return {};
}

namespace {

// Shared by both writers below. `flags` and `mode` are what differ between a
// control file and a cookie jar; the loop around write() does not.
std::expected<void, std::string> write_fd(const std::filesystem::path& path,
                                          std::string_view body, int flags,
                                          mode_t mode, bool sync) {
    const int fd = ::open(path.c_str(), flags, mode);
    if (fd < 0)
        return std::unexpected(std::format("cannot write {}: {}", path.string(),
                                           std::strerror(errno)));

    size_t written = 0;
    while (written < body.size()) {
        const ssize_t n = ::write(fd, body.data() + written, body.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const std::string err = std::format("cannot write {}: {}", path.string(),
                                                std::strerror(errno));
            ::close(fd);
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return std::unexpected(err);
        }
        written += (size_t)n;
    }
    if (sync) ::fdatasync(fd);
    ::close(fd);
    return {};
}

}  // namespace

std::expected<void, std::string> write_file_synced(const std::filesystem::path& path,
                                                   std::string_view body) {
    return write_fd(path, body, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644, true);
}

std::expected<void, std::string> create_private_file(const std::filesystem::path& path,
                                                     std::string_view body) {
    return write_fd(path, body, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600, false);
}

std::expected<void, std::string> atomic_replace(const std::filesystem::path& from,
                                                const std::filesystem::path& to) {
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    if (ec) {
        std::filesystem::remove(from, ec);
        return std::unexpected(std::format("cannot replace {}: {}", to.string(),
                                           ec.message()));
    }
    return {};
}

// --- showing a file to the user ---------------------------------------------
namespace {

// Percent-encode a path into a file:// URI. Hand-rolled and locale-free on
// purpose: a filename comes from a server, so it is attacker-influenced text,
// and `isalnum` under a non-C locale disagrees with itself about bytes over
// 0x7f. Everything that is not an unreserved character is escaped, which for a
// path is the conservative direction -- an over-escaped %2E is still the same
// character to the receiver.
std::string file_uri(const std::filesystem::path& path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "file://";
    for (const unsigned char c : path.string()) {
        const bool unreserved =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '/';
        if (unreserved) {
            out += (char)c;
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0x0f];
        }
    }
    return out;
}

// The environment the file manager is started with: this process's, plus a
// session bus address if siphond was started without one.
//
// It usually has one -- a systemd user unit inherits it -- but "usually" is the
// problem: siphond is socket-activated, so the one case where it is missing is
// the case where nobody was watching. $XDG_RUNTIME_DIR/bus is where the session
// bus has lived since systemd took over its socket, and pointing at a socket
// that is not there costs a failed connect and the xdg-open fallback.
//
// Built before the fork. Everything after a fork in a multithreaded process is
// restricted to what is safe in a signal handler, and allocating is not.
struct ChildEnv {
    std::vector<std::string> storage;
    std::vector<char*> pointers;
};

ChildEnv child_env() {
    ChildEnv env;
    bool has_bus = false;
    // `environ` comes from <unistd.h>. Declaring it here instead would put the
    // declaration inside this anonymous namespace, where it names a different,
    // internal symbol that nothing ever defines.
    for (char** e = ::environ; e && *e; ++e) {
        env.storage.emplace_back(*e);
        if (env.storage.back().starts_with("DBUS_SESSION_BUS_ADDRESS=")) has_bus = true;
    }
    if (!has_bus) {
        if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt) {
            const auto bus = std::filesystem::path(rt) / "bus";
            std::error_code ec;
            if (std::filesystem::exists(bus, ec))
                env.storage.push_back("DBUS_SESSION_BUS_ADDRESS=unix:path=" + bus.string());
        }
    }
    for (auto& s : env.storage) env.pointers.push_back(s.data());
    env.pointers.push_back(nullptr);
    return env;
}

}  // namespace

std::expected<void, std::string> reveal_in_file_manager(const std::filesystem::path& path) {
    if (path.empty()) return std::unexpected("there is no file to show yet");

    std::error_code ec;
    // Three cases, and the middle one is the common one: the file is finished
    // and can be selected; the download is still running so only the folder is
    // worth opening; or it has been moved or deleted since, which is worth
    // saying rather than opening a folder and letting someone hunt for it.
    const bool exists = std::filesystem::exists(path, ec);
    const bool is_dir = exists && std::filesystem::is_directory(path, ec);
    const bool select = exists && !is_dir;
    const std::filesystem::path dir = is_dir ? path : path.parent_path();
    if (!std::filesystem::is_directory(dir, ec))
        return std::unexpected(std::format("{} is not there any more", path.string()));

    const std::string uri_arg = "array:string:" + file_uri(path);
    const std::string dir_arg = dir.string();
    const ChildEnv env = child_env();
    char* const* envp = const_cast<char* const*>(env.pointers.data());

    const pid_t first = ::fork();
    if (first < 0)
        return std::unexpected(std::format("cannot start a file manager: {}",
                                           std::strerror(errno)));

    if (first == 0) {
        // Detach and fork again. A file manager that stayed a child of siphond
        // would be killed with it, and siphond exits as soon as nothing is
        // downloading -- which is exactly when someone asks to see the file.
        ::setsid();
        if (::fork() != 0) ::_exit(0);

        // Grandchild. Nothing above this line is safe to touch: it holds locks
        // taken by threads that do not exist here.
        const int null = ::open("/dev/null", O_RDWR);
        if (null >= 0) {
            ::dup2(null, STDIN_FILENO);
            ::dup2(null, STDOUT_FILENO);
            ::dup2(null, STDERR_FILENO);
            if (null > STDERR_FILENO) ::close(null);
        }
        // Nothing above stderr comes along, for the same reason proc::Child
        // does this: siphond's listening socket and every open download file are
        // in here otherwise, and a file manager is a long-lived process that
        // would hold them for the rest of the session -- long after the daemon
        // that was activated on that socket has exited.
        ::close_range(STDERR_FILENO + 1, ~0U, 0);

        if (select) {
            // ShowItems is the only portable "reveal": it opens the folder with
            // the file selected, which is the whole difference between this and
            // opening a directory and leaving someone to find one name among
            // four hundred. It is a desktop interface rather than a program --
            // Nautilus, Dolphin, Nemo and Thunar all export it -- so it is
            // asked for by bus name, and a desktop that does not answer falls
            // through to the folder below.
            const pid_t bus = ::fork();
            if (bus == 0) {
                const char* argv[] = {
                    "dbus-send", "--session", "--print-reply",
                    "--reply-timeout=20000",
                    "--dest=org.freedesktop.FileManager1",
                    "/org/freedesktop/FileManager1",
                    "org.freedesktop.FileManager1.ShowItems",
                    uri_arg.c_str(),
                    "string:",
                    nullptr,
                };
                ::execvpe("dbus-send", const_cast<char* const*>(argv), envp);
                ::_exit(127);
            }
            if (bus > 0) {
                int status = 0;
                if (::waitpid(bus, &status, 0) == bus && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0)
                    ::_exit(0);
            }
        }

        // No ShowItems, or nothing to select. Opening the containing folder is
        // the honest fallback and is what the GUI has always done.
        const char* argv[] = {"xdg-open", dir_arg.c_str(), nullptr};
        ::execvpe("xdg-open", const_cast<char* const*>(argv), envp);
        ::_exit(127);
    }

    // The intermediate child forks and exits immediately, so this does not
    // wait on the file manager -- it reaps the one process that would otherwise
    // stay a zombie in a daemon that never calls wait().
    int status = 0;
    while (::waitpid(first, &status, 0) < 0 && errno == EINTR) {}
    return {};
}

bool request_daemon_start() {
    // systemd owns the listening socket, so this branch is only reached when
    // the units are installed but the socket unit is not enabled. Not fatal on
    // its own either -- systemd may not be managing this daemon at all -- so the
    // caller retries the connection regardless of what this returns.
    const int rc = std::system("systemctl --user start siphond.service 2>/dev/null");
    if (rc != 0) {
        LOG_DEBUG("systemctl start failed or unavailable");
        return false;
    }
    return true;
}

}  // namespace siphon::plat
