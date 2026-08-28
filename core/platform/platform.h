#pragma once
// The line siphon draws around the operating system.
//
// Everything below this header is portable C++ and libcurl. Everything the two
// supported systems disagree about is declared here and implemented twice --
// once in platform_posix.cpp, once in platform_win32.cpp -- and premake
// compiles exactly one of them. Three other pairs follow the same rule and are
// listed in design/porting-windows.md: the control endpoint (core/ipc_*.cpp),
// subprocesses (core/proc/child_*.cpp) and positional file writes
// (core/store/output_file_*.cpp).
//
// The rule that makes the split worth having: **nothing above this line may
// contain an #ifdef _WIN32.** A conditional in the engine is a second
// implementation nobody can see, and the version of it that is not being
// compiled is the version that rots. If something new needs the OS, it gets a
// declaration here and two definitions, even when one of them is three lines.
//
// The one deliberate exception is proto/siphon_proto.h, which has to stay
// header-only and dependency-free for siphon-host's sake and so carries its own
// small pair of branches. That exception is documented there and is not a
// precedent.

#include "proto/siphon_proto.h"

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace siphon::plat {

// A descriptor on Linux, a kernel object on Windows. Defined in the protocol
// header rather than here so that siphon-host can move frames between two of
// them without linking anything. See the note there.
using proto::Handle;
using proto::kInvalidHandle;

// close() or CloseHandle(). Safe on kInvalidHandle, which is what makes it
// usable in a destructor without a guard.
void close_handle(Handle h);

// --- identity ---------------------------------------------------------------

// A short, filesystem-safe string that differs between users on one machine.
// The uid on Linux; the account name on Windows. Used only where a path has to
// be per-user and there is no home directory to hang it off -- it is a naming
// device, never an authorisation check. What actually keeps other users out is
// the directory mode on Linux and the pipe ACL on Windows.
std::string user_tag();

// This process's id. Only ever used to make a temporary filename unique between
// concurrent siphon processes -- never as a handle, a token, or anything a
// caller acts on.
unsigned long process_id();

// The directory holding the running executable, resolved through /proc/self or
// GetModuleFileName rather than argv[0], which a caller controls. Empty if it
// cannot be determined.
//
// Needed because the artifacts have to find each other: on Windows there is no
// socket activation, so a client that finds no daemon starts siphond.exe from
// beside itself.
std::filesystem::path executable_dir();

// The two ends of Chrome's native messaging port. 0 and 1 on Linux; the values
// GetStdHandle returns on Windows, which are kernel handles and not small
// integers. siphon-host is the only thing that needs them, and it needs them as
// something read_frame can take.
Handle stdin_handle();
Handle stdout_handle();

// Stop a write to a closed peer from killing this process, so it reports a
// failure instead. A client disconnecting mid-reply is completely ordinary; on
// Linux it delivers SIGPIPE, whose default action would take down siphond and
// every running download with it. Windows has no such signal and this is a
// no-op there -- which is exactly why it is a call and not an #ifdef at every
// entry point.
void ignore_broken_pipe();

// --- where things go --------------------------------------------------------
//
// Three directories with three different lifetimes, and conflating any two of
// them is how a download manager ends up leaving session cookies on disk for
// months. They are functions rather than constants because the tests redirect
// them by environment and would otherwise share the real user's task list --
// which has actually happened here once and ate a live download queue.

// The task list and anything else that must survive a reboot.
//   Linux:   $XDG_STATE_HOME/siphon, else ~/.local/state/siphon
//   Windows: %LOCALAPPDATA%\siphon\state
std::filesystem::path state_dir();

// Session-lifetime scratch for things that must NOT survive a logout: the
// cookie jars handed to curl are the whole reason this exists.
//   Linux:   $XDG_RUNTIME_DIR/siphon-<uid>, else /tmp/siphon-<uid>
//   Windows: %LOCALAPPDATA%\Temp\siphon-<user>
//
// Windows has no equivalent of a tmpfs wiped at logout, so the Windows side has
// to delete what it creates rather than rely on the system to. That difference
// is load-bearing for a security property, not a detail -- see
// design/porting-windows.md.
std::filesystem::path runtime_dir();

// Where downloads go when the client did not say. ~/Downloads on Linux; the
// real Downloads known folder on Windows, which is user-relocatable and is
// frequently not under the profile directory at all.
std::filesystem::path downloads_dir();

// --- files ------------------------------------------------------------------

// Write, flush to the platter, then return. The caller renames afterwards; the
// flush is what stops a rename landing before the bytes do, which is how a
// power cut produces an empty control file next to a mostly-downloaded file.
std::expected<void, std::string> write_file_synced(const std::filesystem::path& path,
                                                   std::string_view body);

// Create a file only this user can read, failing if it already exists.
//
// Both halves matter and both are load-bearing. Exclusive creation is what
// stops this being talked into writing through a symlink somebody else planted
// in a shared directory; the mode is set at creation rather than afterwards,
// because a chmod after the fact leaves a window in which the file is readable.
std::expected<void, std::string> create_private_file(const std::filesystem::path& path,
                                                     std::string_view body);

// Move `from` onto `to`, replacing it. Its own function because the platforms
// disagree in a way that would otherwise be found the hard way:
// std::filesystem::rename over an existing file is atomic on POSIX and *fails*
// on Windows. Every control-file save in the engine depends on this succeeding.
std::expected<void, std::string> atomic_replace(const std::filesystem::path& from,
                                                const std::filesystem::path& to);

// Make `dir` reachable by this user and nobody else, creating it if needed. On
// Linux that is mode 0700; on Windows it is a DACL naming the current user.
std::expected<void, std::string> create_private_dir(const std::filesystem::path& dir);

// --- showing a file to the user ---------------------------------------------

// Open the desktop's file manager on `path`, with the file itself selected
// where the desktop can do that. Best-effort by construction: it returns once
// the request has been *made*, not once a window is on screen, because the
// file manager may take seconds to start and nothing here is worth blocking a
// daemon thread on.
//
// So the failures it can report are the ones a client can act on -- the file is
// gone, or nothing on this machine can show it -- and the ones it cannot are
// logged. A caller must never present success as "the folder is open".
//
// The path always comes from the daemon's own record of what it wrote. Nothing
// here takes a path from a client, and nothing here goes through a shell: a
// filename is attacker-influenced text (a server picks it) and the two ways
// that turns into command execution are a shell and an argv built by
// concatenation.
std::expected<void, std::string> reveal_in_file_manager(const std::filesystem::path& path);

// --- starting the daemon ----------------------------------------------------

// Ask the system to start siphond, for a client that connected and found
// nothing listening. Returns whether the request was made, not whether the
// daemon came up -- the caller retries the connection either way.
//
// Linux hands this to systemd, which owns the listening socket, so the retry is
// nearly always unnecessary: a client that connects while siphond is starting
// is queued by the kernel. Windows has no socket activation and no per-user
// service worth the trouble, so the client starts siphond.exe itself and the
// retry loop is doing real work there.
bool request_daemon_start();

}  // namespace siphon::plat
