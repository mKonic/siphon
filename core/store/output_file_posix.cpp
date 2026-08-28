// The Linux half of core/store/output_file.h: pwrite into a fallocate'd file.

#include "core/store/output_file.h"

#include "core/log.h"

#include <cerrno>
#include <cstring>
#include <format>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace siphon::store {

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

    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (reopen ? 0 : O_TRUNC);
    m_handle = ::open(path.c_str(), flags, 0644);
    if (m_handle < 0)
        return std::unexpected(
            std::format("cannot open {}: {}", path.string(), std::strerror(errno)));

    m_path = path;
    m_size = size;
    m_preallocated = false;

    if (size > 0) {
        // fallocate actually reserves blocks, so ENOSPC arrives now rather than
        // at 99%. It is the whole reason to prefer it over ftruncate.
        if (::fallocate(m_handle, 0, 0, (off_t)size) == 0) {
            m_preallocated = true;
        } else if (errno == ENOSPC) {
            const std::string err = std::format(
                "not enough space for {} ({} bytes)", path.string(), size);
            close();
            std::filesystem::remove(path, ec);
            return std::unexpected(err);
        } else {
            // Some filesystems (older network mounts, some FUSE) do not support
            // it. A sparse file via ftruncate still gives correct positional
            // writes; it only gives up the early ENOSPC, so say so once rather
            // than failing a download that would have worked.
            const int fallocate_errno = errno;
            if (::ftruncate(m_handle, (off_t)size) < 0) {
                const std::string err = std::format(
                    "cannot size {} to {} bytes: {}", path.string(), size,
                    std::strerror(errno));
                close();
                return std::unexpected(err);
            }
            LOG_DEBUG("{}: fallocate unavailable ({}), using a sparse file -- a full "
                      "disk will now surface late",
                      path.string(), std::strerror(fallocate_errno));
        }
    }
    return {};
}

std::expected<void, std::string> OutputFile::write_at(int64_t offset, const void* data,
                                                      size_t len) {
    if (!is_open()) return std::unexpected("output file is not open");

    const auto* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        // A short pwrite is normal for large buffers and is not an error; only
        // a negative return is. Treating a short write as failure here would
        // fail downloads at random sizes.
        const ssize_t n = ::pwrite(m_handle, p, len, (off_t)offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(std::format("write to {} at offset {}: {}",
                                               m_path.string(), offset,
                                               std::strerror(errno)));
        }
        if (n == 0) return std::unexpected("write returned 0 bytes");
        p += n;
        len -= (size_t)n;
        offset += n;
    }
    return {};
}

std::expected<void, std::string> OutputFile::truncate(int64_t size) {
    if (!is_open()) return std::unexpected("truncate on a file that is not open");
    if (size < 0) return std::unexpected("cannot truncate to a negative size");
    if (::ftruncate(m_handle, (off_t)size) != 0)
        return std::unexpected(std::format("cannot truncate {} to {}: {}",
                                           m_path.string(), size,
                                           std::strerror(errno)));
    m_size = size;
    return {};
}

void OutputFile::sync() {
    if (is_open()) ::fdatasync(m_handle);
}

void OutputFile::close() {
    plat::close_handle(m_handle);
    m_handle = plat::kInvalidHandle;
}

}  // namespace siphon::store
