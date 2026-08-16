#pragma once
// Who is downloading which bytes, and how that changes while they do.
//
// A fixed N-way split decides the whole shape of the download before a single
// byte has arrived, and then the download ends when its *slowest* range does.
// One segment behind a congested route or a throttled edge node holds up a file
// whose other seven connections finished minutes ago. That is the failure the
// predecessor had, and it is not a tuning problem -- it is what committing to a
// carve-up in advance means.
//
// So the map is dynamic. A connection that finishes its range does not exit; it
// steals the upper half of whichever segment has the most bytes left, and the
// donor simply stops earlier than it expected to. Work migrates towards
// whichever connections are actually moving.
//
// --- claim, then write ------------------------------------------------------
//
// The interface is `claim()`, not "read the cursor and write". That is not
// decoration; it is the fix for a real race that a randomised test found and
// that the obvious design has:
//
//   A connection reads `end`, sizes a write against it, and starts writing.
//   A stealer lowers `end` to the midpoint and hands [mid, old_end) to someone
//   else. The first connection is still writing against the old end and runs
//   past mid. Both connections now write the same bytes.
//
// Two separate atomics cannot close that window, because the size of the write
// and the decision to allow it have to be one indivisible step. So a connection
// *claims* a byte range -- under the map's lock, in a few nanoseconds -- and
// then writes it outside the lock. A claim and a steal cannot interleave, so a
// stolen range is never one that has already been handed out.
//
// The lock is not on the hot path in any meaningful sense: it is held for a
// compare and two stores, once per chunk libcurl delivers, while the write
// itself -- the part that touches the disk -- happens outside it.
//
// The invariant every test in `segments` exists to defend: at all times the
// live intervals `[cursor, end)` are disjoint, and their union plus everything
// already claimed is exactly `[0, total)`. No gap, no overlap, no byte fetched
// twice.

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace siphon::segment {

// A half-open byte range owned by one connection. Both fields are guarded by
// the owning SegmentMap's mutex -- read them through the map, never directly.
struct Segment {
    int id = 0;
    int64_t start = 0;   // where this segment began; never changes
    int64_t cursor = 0;  // next unclaimed byte
    int64_t end = 0;     // exclusive; a thief may LOWER this, never raise it
};

// A plain copy for serialising to the sidecar and for reporting.
struct SegmentState {
    int id = 0;
    int64_t start = 0;
    int64_t cursor = 0;
    int64_t end = 0;
};

// A byte range this connection now owns exclusively and must write.
struct Claim {
    int64_t offset = 0;
    int64_t length = 0;
    bool empty() const { return length <= 0; }
};

class SegmentMap {
public:
    // A whole file as one segment. `total` may be -1 when the server would not
    // say, in which case the map holds a single unbounded segment and nothing
    // can ever be split off it -- which is correct: you cannot divide a length
    // you do not know.
    explicit SegmentMap(int64_t total);

    // Restore an interrupted download. Ranges are validated: overlapping or
    // out-of-order state from a corrupted sidecar is rejected rather than
    // resumed, because resuming from a bad map writes bytes to wrong offsets.
    static std::unique_ptr<SegmentMap> restore(int64_t total,
                                               const std::vector<SegmentState>& state,
                                               std::string& error);

    // Take exclusive ownership of up to `want` bytes at the head of `seg`.
    // An empty claim means the segment is finished -- possibly because it was
    // stolen from mid-flight, which the caller cannot distinguish and does not
    // need to.
    Claim claim(Segment* seg, int64_t want);

    // Give a claim back after a failed write. Only valid for the most recent
    // claim on that segment; anything else is a bug and is ignored rather than
    // corrupting the map. Without this, a write that fails leaves the cursor
    // past bytes that were never written and the sidecar records a lie.
    void unclaim(Segment* seg, const Claim& claim);

    // Take the upper half of whichever live segment has the most left. Returns
    // nullptr when no segment has at least `min_split * 2` bytes remaining --
    // splitting below that trades a connection setup and a TLS handshake for
    // less work than the handshake costs.
    //
    // The donor is never told. Its next claim simply comes back empty.
    Segment* steal(int64_t min_split);

    // Hand out the initial segment to the first connection.
    Segment* first();

    // Every segment with work left, lowest offset first. This is what a resumed
    // download starts connections against -- an interrupted transfer comes back
    // with several partial segments, not one.
    std::vector<Segment*> incomplete();

    // Bytes claimed across every segment.
    int64_t downloaded() const;
    bool complete() const;
    int64_t total() const { return m_total; }

    // What a segment has left, for tests and reporting.
    int64_t remaining_of(const Segment* seg) const;

    std::vector<SegmentState> snapshot() const;
    size_t segment_count() const;

    // Assert the disjointness invariant right now. Returns an empty string when
    // the map is sound, else what is wrong with it.
    std::string check_invariants() const;

private:
    Segment* add_locked(int64_t start, int64_t end);
    std::vector<SegmentState> snapshot_locked() const;

    mutable std::mutex m_mutex;
    std::vector<std::unique_ptr<Segment>> m_segments;
    int64_t m_total = -1;
    int m_next_id = 0;
};

}  // namespace siphon::segment
