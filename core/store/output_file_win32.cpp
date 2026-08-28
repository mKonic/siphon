// The Windows half of core/store/output_file.h.
//
// ---------------------------------------------------------------------------
// STATUS: scaffolding. Written on Linux, never compiled, never run. The Linux
// session owns core/store/output_file.h (the contract); this file is yours.
// ---------------------------------------------------------------------------
//
// The property to preserve above all others: **write_at must be safe to call
// concurrently on one object from every segment thread.** That is what lets the
// engine write in place with no `.part` files, no merge pass and no lock on the
// hot path, and it is the single biggest structural difference from the
// predecessor to this project. pwrite() gives it on Linux by not touching the
// file offset. Here it comes from putting the offset in the OVERLAPPED, which
// WriteFile uses instead of the handle's own position -- provided the handle was
// opened with FILE_FLAG_OVERLAPPED and provided each call has its own OVERLAPPED
// on its own stack. Sharing one OVERLAPPED between threads reintroduces exactly
// the shared cursor this design exists to avoid.

#include "core/store/output_file.h"

#include "core/log.h"

#include <format>
#include <utility>

#include <windows.h>

namespace siphon::store {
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

}  // namespace

OutputFile::~OutputFile() { close(); }

OutputFile::OutputFile(OutputFile&& other) noexcept
    : m_handle(std::exchange(other.m_handle, plat::kInvalidHandle)),
      m_size(std::exchange(other.m_size, -1)),
      m_preallocated(std::exchange(other.m_preallocated, false)),
      m_path(std::move(other.m_path)) {}

OutputFile& OutputFile::operator=(OutputFile&& other) noexcept {
    if (this != &other) {
        close();
        m_handle = std::exchange(other.m_handle, plat::kInvalidHandle);
        m_size = std::exchange(other.m_size, -1);
        m_preallocated = std::exchange(other.m_preallocated, false);
        m_path = std::move(other.m_path);
    }
    return *this;
}

std::expected<void, std::string> OutputFile::open(const std::filesystem::path& path,
                                                  int64_t size, bool reopen) {
    close();

    std::error_code ec;
    if (const auto parent = path.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec)
            return std::unexpected(
                std::format("cannot create {}: {}", parent.string(), ec.message()));
    }

    // FILE_SHARE_READ so a user can watch the file grow, or hash it, without
    // failing the download. Not FILE_SHARE_WRITE: two writers on one output
    // file is never something siphon wants to survive quietly.
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             reopen ? OPEN_ALWAYS : CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::unexpected(
            std::format("cannot open {}: {}", path.string(), last_error()));

    m_handle = (plat::Handle)h;
    m_path = path;
    m_size = size;
    m_preallocated = false;

    if (size > 0) {
        // TODO(win32): reserve the space, and be honest about whether it worked.
        //
        // SetFilePointerEx + SetEndOfFile sizes the file but leaves it *sparse*
        // on NTFS -- the blocks are not reserved, so "the disk is full" still
        // arrives at 99%, which is the exact failure preallocation exists to
        // prevent. m_preallocated must stay false in that case; the flag is not
        // decoration, callers report it and the sparse fallback is a real
        // degradation.
        //
        // SetFileValidData does reserve, and needs SE_MANAGE_VOLUME_NAME, which
        // an ordinary user does not have. It also exposes whatever was in those
        // clusters until they are overwritten -- for a file the user is about to
        // fill completely that is arguably fine, but it is a decision to make
        // deliberately and write down, not to slip in.
        //
        // Recommended: size with SetEndOfFile, leave m_preallocated false, and
        // check free space against `size` up front so the common case still
        // fails in the first second rather than the last.
        LARGE_INTEGER end{};
        end.QuadPart = size;
        if (!::SetFilePointerEx(h, end, nullptr, FILE_BEGIN) || !::SetEndOfFile(h)) {
            const std::string err = std::format("cannot size {} to {} bytes: {}",
                                                path.string(), size, last_error());
            close();
            return std::unexpected(err);
        }
        LOG_DEBUG("{}: sized to {} bytes without reserving blocks -- a full disk will "
                  "surface late",
                  path.string(), size);
    }
    return {};
}

std::expected<void, std::string> OutputFile::write_at(int64_t offset, const void* data,
                                                      size_t len) {
    if (!is_open()) return std::unexpected("output file is not open");

    const auto* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        // On this thread's stack, per call. See the note at the top of the file:
        // one OVERLAPPED per in-flight write is what keeps concurrent write_at
        // calls independent.
        OVERLAPPED ov{};
        ov.Offset = (DWORD)(offset & 0xFFFFFFFF);
        ov.OffsetHigh = (DWORD)((uint64_t)offset >> 32);

        const DWORD want = (DWORD)(len > 0x10000000 ? 0x10000000 : len);
        DWORD put = 0;
        if (!::WriteFile((HANDLE)m_handle, p, want, &put, &ov)) {
            // TODO(win32): a handle opened FILE_FLAG_OVERLAPPED can return
            // ERROR_IO_PENDING even for a write that will complete promptly.
            // That is not a failure -- GetOverlappedResult(..., TRUE) waits for
            // it. Treating it as an error here fails downloads at random sizes,
            // which is the hardest kind of bug to attribute.
            if (::GetLastError() == ERROR_IO_PENDING) {
                if (!::GetOverlappedResult((HANDLE)m_handle, &ov, &put, TRUE))
                    return std::unexpected(std::format("write to {} at offset {}: {}",
                                                       m_path.string(), offset,
                                                       last_error()));
            } else {
                return std::unexpected(std::format("write to {} at offset {}: {}",
                                                   m_path.string(), offset,
                                                   last_error()));
            }
        }
        if (put == 0) return std::unexpected("write returned 0 bytes");
        p += put;
        len -= put;
        offset += put;
    }
    return {};
}

std::expected<void, std::string> OutputFile::truncate(int64_t size) {
    if (!is_open()) return std::unexpected("truncate on a file that is not open");
    if (size < 0) return std::unexpected("cannot truncate to a negative size");

    // TODO(win32): SetFilePointerEx moves the shared file position, which is
    // exactly the thing write_at is written to avoid depending on. It is safe
    // only because truncate() is called when no segment is writing -- at the end
    // of a transfer. If that ever stops being true this needs
    // SetFileInformationByHandle(FileEndOfFileInfo), which does not touch the
    // position.
    LARGE_INTEGER end{};
    end.QuadPart = size;
    if (!::SetFilePointerEx((HANDLE)m_handle, end, nullptr, FILE_BEGIN) ||
        !::SetEndOfFile((HANDLE)m_handle))
        return std::unexpected(std::format("cannot truncate {} to {}: {}",
                                           m_path.string(), size, last_error()));
    m_size = size;
    return {};
}

void OutputFile::sync() {
    if (is_open()) ::FlushFileBuffers((HANDLE)m_handle);
}

void OutputFile::close() {
    plat::close_handle(m_handle);
    m_handle = plat::kInvalidHandle;
}

}  // namespace siphon::store
