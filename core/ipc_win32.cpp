// The Windows half of core/ipc.h: a named pipe.
//
// ---------------------------------------------------------------------------
// STATUS: scaffolding. Written on Linux, never compiled by a Windows compiler,
// never run. The Linux session owns core/ipc.h (the contract); this file is
// yours. design/porting-windows.md §"the control endpoint" has the reasoning
// behind the choices sketched here and the protocol for changing them.
// ---------------------------------------------------------------------------
//
// Why a named pipe and not AF_UNIX. Windows 10 1803 and later do support unix
// sockets over Winsock, which would make this file almost a copy of
// ipc_posix.cpp -- tempting, and wrong for two reasons that are both load
// bearing here:
//
//   1. **Peer identity.** SO_PEERCRED has no Windows equivalent, and the daemon
//      refusing connections from other users is not a nicety: anything that can
//      reach this endpoint can ask siphond to write a file of its choosing to
//      disk. A named pipe answers the question directly -- ImpersonateNamed-
//      PipeClient plus GetTokenInformation gives the caller's SID -- and an
//      AF_UNIX socket on Windows gives nothing.
//   2. **Access control.** The POSIX side leans on a 0700 directory. Windows
//      unix sockets sit in the filesystem, and whether their ACL is honoured
//      depends on where they land; a pipe carries its own DACL, applied at
//      creation, which is the same property stated directly rather than
//      inherited from a directory.
//
// The cost is that the accept loop cannot be a poll(): a pipe server creates an
// instance, waits for a client on it, and creates the next instance. That is
// what CreateNamedPipe + overlapped ConnectNamedPipe + WaitForMultipleObjects
// below is doing, and it is why Listener owns more state here than on Linux.

#include "core/ipc.h"
#include "core/log.h"

#include <format>

#include <sddl.h>       // ConvertStringSecurityDescriptorToSecurityDescriptor
#include <windows.h>

namespace siphon::ipc {
namespace {

std::string last_error(DWORD code = ::GetLastError()) {
    char* buf = nullptr;
    const DWORD n = ::FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, (char*)&buf, 0, nullptr);
    std::string out = n && buf ? std::string(buf, n) : std::format("error {}", code);
    if (buf) ::LocalFree(buf);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// TODO(win32): the DACL that replaces the 0700 directory. "D:P(A;;GA;;;OW)" is
// a protected DACL granting all access to the object's owner and nothing to
// anyone else -- no inheritance, so it does not matter what the pipe namespace
// grants by default. Verify this against a real second user before trusting it;
// getting it wrong reopens exactly the hole the POSIX side closes with a mode.
bool owner_only_sa(SECURITY_ATTRIBUTES& sa, PSECURITY_DESCRIPTOR& sd) {
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sd, nullptr))
        return false;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    return true;
}

// One pipe instance, created disconnected and waiting.
HANDLE make_instance(const std::string& name, std::string& err) {
    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!owner_only_sa(sa, sd)) {
        err = std::format("cannot build the pipe's ACL: {}", last_error());
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = ::CreateNamedPipeA(
        name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        64 * 1024, 64 * 1024, 0, &sa);
    if (sd) ::LocalFree(sd);
    if (h == INVALID_HANDLE_VALUE)
        err = std::format("cannot create {}: {}", name, last_error());
    return h;
}

}  // namespace

SocketResult listen_at(const std::string& endpoint) {
    SocketResult r;
    // No stale-endpoint problem to solve: a pipe name exists only while a
    // process holds an instance of it, so the Linux dance of "is anything
    // actually listening there" has nothing to check. A second daemon fails at
    // creation instead -- but only if the first used the same name, which is why
    // the name is per-user rather than global.
    HANDLE h = make_instance(endpoint, r.error);
    if (h == INVALID_HANDLE_VALUE) return r;
    r.handle = (plat::Handle)h;
    return r;
}

SocketResult connect_to(const std::string& endpoint, bool start_daemon) {
    SocketResult r;
    for (int attempt = 0; attempt < 2; ++attempt) {
        HANDLE h = ::CreateFileA(endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            r.handle = (plat::Handle)h;
            return r;
        }
        const DWORD saved = ::GetLastError();

        // TODO(win32): ERROR_PIPE_BUSY means the daemon is there but every
        // instance is in use -- WaitNamedPipe and retry, do not treat it as
        // "not running". Failing here would start a second daemon on a busy
        // machine, which is the one outcome this must never produce.
        if (saved == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeA(endpoint.c_str(), 5000);
            continue;
        }

        if (!start_daemon || attempt == 1) {
            r.error = std::format("cannot reach siphond at {}: {}", endpoint,
                                  last_error(saved));
            return r;
        }
        LOG_DEBUG("no daemon at {}, starting one", endpoint);
        plat::request_daemon_start();
        // TODO(win32): the daemon needs a moment to create its first instance.
        // Linux does not need this because systemd binds the socket before the
        // daemon exists at all; here the race is real and a bare retry loses it.
        ::Sleep(200);
    }
    return r;
}

uint64_t endpoint_stamp(const std::string& endpoint) {
    (void)endpoint;
    return 0;
}

void remove_endpoint_if_ours(const std::string& endpoint, uint64_t stamp) {
    // Nothing to do, and nothing that could go wrong: a pipe name is not a
    // filesystem entry. It exists while some process holds an instance of it
    // and disappears when the last one is closed, so there is no stale endpoint
    // to clean up and no live one to delete by mistake. The Linux side has both
    // problems and the header explains what they cost.
    (void)endpoint;
    (void)stamp;
}

bool peer_is_self(plat::Handle conn) {
    // TODO(win32): the security check the whole endpoint design exists for, and
    // it is not implemented. The shape:
    //
    //   ImpersonateNamedPipeClient(h)
    //   OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &client)
    //   RevertToSelf()                    <-- on every path, including failure
    //   GetTokenInformation(client, TokenUser, ...)   -> the caller's SID
    //   compare against this process's own TokenUser SID with EqualSid
    //
    // Returning true unconditionally, as this does now, means any local process
    // can drive the daemon. That is acceptable in scaffolding that has never
    // run and unacceptable the moment a Windows build is used for real -- this
    // is the first thing to implement, before anything else in the port.
    (void)conn;
    LOG_WARN("peer_is_self is not implemented on Windows; accepting every local caller");
    return true;
}

// --- Listener ---------------------------------------------------------------

std::expected<std::unique_ptr<Listener>, std::string> Listener::create(
    const std::string& endpoint) {
    // TODO(win32): the parts that have no Linux counterpart.
    //
    //   - m_stop is a manual-reset event, not a signalfd. SetConsoleCtrlHandler
    //     signals it for Ctrl+C and for the console-close and logoff events; a
    //     handler that returns without waiting lets Windows kill the process
    //     while a download is mid-write, so it must block until the daemon has
    //     finished shutting down.
    //   - m_owns_endpoint is always true: there is no socket activation, so
    //     nothing ever hands this daemon a bound endpoint. Idle-exit is
    //     therefore *off* on Windows, because nothing would restart it.
    //   - the pipe instance has to be created here and reconnected after every
    //     accept, so a client is never refused between instances.
    auto self = std::unique_ptr<Listener>(new Listener());
    self->m_endpoint = endpoint;
    self->m_owns_endpoint = true;

    HANDLE stop = ::CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!stop) return std::unexpected(std::format("cannot create the stop event: {}",
                                                  last_error()));
    self->m_stop = (plat::Handle)stop;

    auto listener = listen_at(endpoint);
    if (!listener.ok()) return std::unexpected(listener.error);
    self->m_listen = listener.handle;
    return self;
}

Listener::~Listener() {
    plat::close_handle(m_stop);
    plat::close_handle(m_listen);
    // Nothing to unlink: the name goes away with the last instance handle.
}

Listener::Event Listener::wait(std::chrono::milliseconds timeout) {
    // TODO(win32): overlapped ConnectNamedPipe, then WaitForMultipleObjects on
    // { the OVERLAPPED's event, m_stop }.
    //
    // The trap that will cost an afternoon if it is not planned for:
    // ConnectNamedPipe returns FALSE with ERROR_PIPE_CONNECTED when a client
    // connected between CreateNamedPipe and this call. That is *success* -- the
    // client is attached and waiting -- and treating a FALSE return as an error
    // drops the first connection after every accept, which looks like a flaky
    // client rather than a server bug.
    //
    // The other one: the OVERLAPPED and its event must outlive this call. A
    // stack OVERLAPPED that goes out of scope while the I/O is still pending
    // corrupts whatever now occupies that memory, and the corruption surfaces
    // somewhere unrelated.
    (void)timeout;
    return Event::Error;
}

SocketResult Listener::accept() {
    // TODO(win32): after wait() reports Client, the connected instance in
    // m_listen *is* the connection. Hand it to the caller and immediately
    // create a fresh instance for m_listen, or the next client is refused with
    // ERROR_FILE_NOT_FOUND while this one is being served.
    //
    // peer_is_self() gates it, exactly as on Linux -- and see the TODO there.
    SocketResult r;
    r.error = "the Windows accept loop is not implemented yet";
    return r;
}

}  // namespace siphon::ipc
