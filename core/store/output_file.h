#pragma once
// The output file, written in place.
//
// Every connection `pwrite()`s at its own absolute offset into one preallocated
// file. There are no `.part` files and there is no merge step, which is the
// single biggest structural difference from the predecessor: writing N part
// files and concatenating them at the end costs twice the disk writes, twice
// the peak space, and a stall at 100% proportional to the file size -- on a
// 40 GB download that stall is minutes of apparently-hung UI.
//
// Preallocating also moves "the disk is full" from 99% to the first second,
// which is the difference between a wasted hour and an immediate error.

#include "core/platform/platform.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>

namespace siphon::store {

class OutputFile {
public:
    OutputFile() = default;
    ~OutputFile();
    OutputFile(OutputFile&& other) noexcept;
    OutputFile& operator=(OutputFile&& other) noexcept;
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    // Create or reopen `path` and reserve `size` bytes. `size` may be -1 when
    // the server would not say how big the file is, in which case nothing is
    // preallocated and writes simply extend the file.
    //
    // `reopen` keeps whatever is already on disk, for resuming; otherwise an
    // existing file is truncated.
    std::expected<void, std::string> open(const std::filesystem::path& path,
                                          int64_t size, bool reopen = false);

    // Positional write. Thread-safe with respect to other write_at calls on the
    // same object, and that property is what lets every segment share one
    // handle with no lock -- so both implementations have to preserve it.
    // pwrite() does not touch the shared file offset; on Windows the offset
    // rides in the OVERLAPPED rather than in the handle, which gets there a
    // different way but ends up in the same place.
    std::expected<void, std::string> write_at(int64_t offset, const void* data,
                                              size_t len);

    // Flush to the device. Called at pause and at completion, not per write --
    // an fsync per chunk would make the download disk-bound for no benefit,
    // since a crash mid-download is recovered from the sidecar, not from the
    // file's durability.
    // Cut the file to `size`. For a transfer whose real length is only known
    // once it ends: open() preallocated against a claim, and without this a
    // stream that turned out shorter leaves a file padded with zeroes that opens
    // and looks whole.
    std::expected<void, std::string> truncate(int64_t size);

    void sync();
    void close();

    bool is_open() const { return m_handle != plat::kInvalidHandle; }
    const std::filesystem::path& path() const { return m_path; }
    int64_t size() const { return m_size; }
    // True when the space was actually reserved rather than merely promised by
    // a sparse file. A sparse fallback means ENOSPC can still arrive late.
    bool preallocated() const { return m_preallocated; }

private:
    plat::Handle m_handle = plat::kInvalidHandle;
    int64_t m_size = -1;
    bool m_preallocated = false;
    std::filesystem::path m_path;
};

}  // namespace siphon::store
