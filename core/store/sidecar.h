#pragma once
// The `<file>.siphon` control file: what a resumed download needs to know.
//
// Shape borrowed from aria2's `.aria2` file, and for its reason: the data lives
// at its final path from the first byte, and a separate small file records how
// much of it is real. The presence of the sidecar *is* the "this file is
// incomplete" flag, so there is no rename dance and no half-written file
// wearing a name that suggests it is finished.
//
// --- what makes a resume safe -----------------------------------------------
//
// Bytes on disk are worthless without evidence that they came from the same
// file the server is still serving. So the sidecar stores the validators --
// ETag, Last-Modified, length -- and a resume revalidates before writing a
// single byte. If the file moved underneath, the download restarts instead of
// splicing two versions together, because a file assembled from two revisions
// is corrupt in a way no length check catches and no user can diagnose.
//
// `If-Range` on every resumed request makes the server enforce the same rule
// independently. Two mechanisms for one guarantee, because the cost of getting
// this wrong is silent.

#include "core/segment/segment_map.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace siphon::store {

struct Sidecar {
    // Bumped when the fields change incompatibly. An unrecognised version is
    // discarded rather than guessed at -- a misread segment map writes bytes to
    // wrong offsets, which is the one outcome worth restarting a download to
    // avoid.
    static constexpr int kFormat = 1;

    std::string url;            // what the user asked for
    std::string final_url;      // where the redirects ended up
    int64_t total = -1;
    std::string etag;
    std::string last_modified;
    std::vector<segment::SegmentState> segments;

    // The control file for a given output file.
    static std::filesystem::path path_for(const std::filesystem::path& output);

    // Write durably: a temporary file in the same directory, then rename. A
    // rename is atomic within a filesystem, so a crash mid-write leaves either
    // the old sidecar or the new one -- never a truncated one, which would look
    // like a corrupt resume and cost the whole download.
    std::expected<void, std::string> save(const std::filesystem::path& output) const;

    static std::expected<Sidecar, std::string> load(const std::filesystem::path& output);

    // Does this saved state describe the file the server is offering now?
    // Returns an empty string when it does, else why it does not -- phrased for
    // a log line a person will read.
    std::string mismatch_against(int64_t total, const std::string& etag,
                                 const std::string& last_modified) const;

    static void remove(const std::filesystem::path& output);
};

}  // namespace siphon::store
