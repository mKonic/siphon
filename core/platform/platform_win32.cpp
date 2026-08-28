// The Windows half of core/platform/platform.h.
//
// ---------------------------------------------------------------------------
// STATUS: scaffolding. Written on Linux, never compiled by a Windows compiler,
// never run. Treat every line here as a proposal, not as working code. The
// Linux session owns platform.h (the declarations); this file is yours.
//
// If a signature in platform.h turns out to be wrong for Windows, say so rather
// than working around it locally -- a Windows-shaped workaround inside this file
// is invisible to the other half and will be re-broken by the next change on
// that side. design/porting-windows.md has the protocol for that.
// ---------------------------------------------------------------------------

#include "core/platform/platform.h"

#include "core/log.h"

#include <format>
#include <vector>

#include <shlobj.h>     // SHGetKnownFolderPath
#include <windows.h>

namespace siphon::plat {
namespace {

// FormatMessage in one call, because every failure path below wants it and
// GetLastError() as a bare number is useless in a message a person reads.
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

std::filesystem::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (::SHGetKnownFolderPath(id, 0, nullptr, &raw) != S_OK) return {};
    std::filesystem::path p(raw);
    ::CoTaskMemFree(raw);
    return p;
}

}  // namespace

void close_handle(Handle h) {
    if (h != kInvalidHandle && (HANDLE)h != nullptr) ::CloseHandle((HANDLE)h);
}

std::string user_tag() {
    char name[UNLEN + 1] = "user";
    DWORD len = sizeof(name);
    ::GetUserNameA(name, &len);
    // A username may contain characters a path cannot. Only the ones Windows
    // actually forbids are replaced; leaving the rest alone keeps the directory
    // recognisable to the person it belongs to.
    std::string tag(name);
    for (char& c : tag)
        if (std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) c = '_';
    return tag;
}

unsigned long process_id() { return ::GetCurrentProcessId(); }

Handle stdin_handle() { return (Handle)::GetStdHandle(STD_INPUT_HANDLE); }
Handle stdout_handle() { return (Handle)::GetStdHandle(STD_OUTPUT_HANDLE); }

// Nothing to do: a write to a broken pipe returns ERROR_BROKEN_PIPE, which the
// callers already treat as the peer having gone away.
void ignore_broken_pipe() {}

std::filesystem::path executable_dir() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0) return {};
        if (n < buf.size()) break;
        buf.resize(buf.size() * 2);   // MAX_PATH is not a limit on a long path
    }
    return std::filesystem::path(buf.data()).parent_path();
}

std::filesystem::path state_dir() {
    // The tests redirect this by environment on both platforms; honouring the
    // XDG variable here as well is not portability theatre, it is what lets one
    // test body cover both. See the note in platform.h.
    if (const char* s = std::getenv("XDG_STATE_HOME"); s && *s)
        return std::filesystem::path(s) / "siphon";
    auto base = known_folder(FOLDERID_LocalAppData);
    if (base.empty()) base = std::filesystem::temp_directory_path();
    return base / "siphon" / "state";
}

std::filesystem::path runtime_dir() {
    // TODO(win32): Windows has nothing with $XDG_RUNTIME_DIR's lifetime -- no
    // per-session directory the system wipes at logout. The cookie jars written
    // here are session credentials, so the guarantee has to be produced rather
    // than inherited:
    //
    //   - the daemon deletes this directory on clean shutdown, and
    //   - sweeps anything left by a previous run at startup, because a crash is
    //     exactly when the guarantee matters and exactly when shutdown did not
    //     happen.
    //
    // Neither of those exists yet. Until they do, a crash leaves cookies in
    // %LOCALAPPDATA%\Temp until something else cleans it. This is the most
    // security-relevant gap in the port; see design/porting-windows.md.
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt)
        return std::filesystem::path(rt) / std::format("siphon-{}", user_tag());
    return std::filesystem::temp_directory_path() / std::format("siphon-{}", user_tag());
}

std::filesystem::path downloads_dir() {
    // Not %USERPROFILE%\Downloads. The Downloads folder is relocatable and is
    // frequently moved off the system drive precisely by the people who install
    // a download manager, and a hardcoded profile path silently ignores that.
    auto d = known_folder(FOLDERID_Downloads);
    if (!d.empty()) return d;
    auto profile = known_folder(FOLDERID_Profile);
    return (profile.empty() ? std::filesystem::path(".") : profile) / "Downloads";
}

std::expected<void, std::string> create_private_dir(const std::filesystem::path& dir) {
    // TODO(win32): creates the directory but does NOT restrict it. The POSIX
    // half sets 0700, and callers rely on that -- runtime_dir() holds cookie
    // jars. The real version needs a SECURITY_ATTRIBUTES carrying a DACL with
    // one ACE for the current user's SID and no inherited ACEs, passed to
    // CreateDirectoryW; the default DACL inherits from the parent, which under
    // %LOCALAPPDATA% is the user but under a redirected TEMP may not be.
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return std::unexpected(std::format("cannot create {}: {}", dir.string(),
                                           ec.message()));
    return {};
}

namespace {

std::expected<void, std::string> write_handle(const std::filesystem::path& path,
                                              std::string_view body, DWORD disposition,
                                              bool sync) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, disposition,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::unexpected(std::format("cannot write {}: {}", path.string(),
                                           last_error()));

    size_t written = 0;
    while (written < body.size()) {
        DWORD put = 0;
        if (!::WriteFile(h, body.data() + written, (DWORD)(body.size() - written), &put,
                         nullptr) ||
            put == 0) {
            const std::string err = std::format("cannot write {}: {}", path.string(),
                                                last_error());
            ::CloseHandle(h);
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return std::unexpected(err);
        }
        written += put;
    }
    if (sync) ::FlushFileBuffers(h);
    ::CloseHandle(h);
    return {};
}

}  // namespace

std::expected<void, std::string> write_file_synced(const std::filesystem::path& path,
                                                   std::string_view body) {
    return write_handle(path, body, CREATE_ALWAYS, true);
}

std::expected<void, std::string> create_private_file(const std::filesystem::path& path,
                                                     std::string_view body) {
    // CREATE_NEW is the O_EXCL half and is correct as written. The *private*
    // half is not: this inherits the parent directory's ACL.
    //
    // TODO(win32): pass a SECURITY_ATTRIBUTES with an owner-only DACL, the same
    // one create_private_dir needs. Until then this file is as readable as the
    // directory it sits in, which is the property the POSIX side deliberately
    // does not rely on.
    return write_handle(path, body, CREATE_NEW, false);
}

std::expected<void, std::string> atomic_replace(const std::filesystem::path& from,
                                                const std::filesystem::path& to) {
    // NOT std::filesystem::rename: on Windows that fails when the destination
    // exists, which is every control-file save after the first. MOVEFILE_-
    // REPLACE_EXISTING is the replacement, and WRITE_THROUGH makes it durable
    // rather than merely ordered.
    if (!::MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const std::string err = std::format("cannot replace {}: {}", to.string(),
                                            last_error());
        std::error_code ec;
        std::filesystem::remove(from, ec);
        return std::unexpected(err);
    }
    return {};
}

std::expected<void, std::string> reveal_in_file_manager(const std::filesystem::path& path) {
    if (path.empty()) return std::unexpected("there is no file to show yet");

    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    const bool is_dir = exists && std::filesystem::is_directory(path, ec);
    const std::filesystem::path dir = is_dir ? path : path.parent_path();
    if (!std::filesystem::is_directory(dir, ec))
        return std::unexpected(std::format("{} is not there any more", path.string()));

    // TODO(win32): SHOpenFolderAndSelectItems is the real equivalent of the
    // ShowItems call the Linux half makes -- it opens Explorer with the file
    // selected rather than just opening the folder. It needs COM initialised on
    // this thread (CoInitializeEx) and an ITEMIDLIST for the file, and it is
    // worth doing properly: `explorer /select,` below is the fallback, and it
    // is genuinely a fallback -- it takes one path on a command line, so a
    // filename with a comma in it selects the wrong thing or nothing.
    //
    // Note the asymmetry with the Linux half: there is no double fork here and
    // there should not be one. Explorer is not a child of this process in any
    // sense that matters -- CreateProcess with DETACHED_PROCESS is enough, and
    // the handles are closed immediately so nothing is left to wait on.
    std::wstring cmd;
    if (exists && !is_dir)
        cmd = L"explorer.exe /select,\"" + path.wstring() + L"\"";
    else
        cmd = L"explorer.exe \"" + dir.wstring() + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                          DETACHED_PROCESS, nullptr, nullptr, &si, &pi))
        return std::unexpected(std::format("cannot open Explorer: {}", last_error()));

    // explorer.exe returns 1 even when it succeeds, so there is nothing here
    // worth waiting for -- which matches the contract: the call reports that the
    // request was made, not that a window appeared.
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return {};
}

bool request_daemon_start() {
    // No socket activation on Windows, so the client starts the daemon itself.
    // siphond.exe is looked for beside the running executable rather than on
    // PATH: all four artifacts install into one directory, and a PATH lookup
    // would let anything earlier on PATH answer to the name.
    const auto exe = executable_dir() / "siphond.exe";
    std::error_code ec;
    if (!std::filesystem::exists(exe, ec)) {
        LOG_DEBUG("no siphond.exe beside this binary at {}", exe.string());
        return false;
    }

    // TODO(win32): DETACHED_PROCESS keeps the daemon off this console, but the
    // daemon must also survive the client that started it -- verify that a
    // console client exiting does not take it down, and that two clients racing
    // to start it produce one daemon (listen_at refusing the second is the
    // backstop, but the loser must then retry the connection rather than
    // report a failure).
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = exe.wstring();
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                          DETACHED_PROCESS | CREATE_NO_WINDOW, nullptr, nullptr, &si,
                          &pi)) {
        LOG_DEBUG("cannot start {}: {}", exe.string(), last_error());
        return false;
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
}

}  // namespace siphon::plat
