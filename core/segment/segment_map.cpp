#include "core/segment/segment_map.h"

#include "core/log.h"

#include <algorithm>
#include <format>

namespace siphon::segment {

SegmentMap::SegmentMap(int64_t total) : m_total(total) {
    std::lock_guard lk(m_mutex);
    // An unknown length is represented by an end of -1, which leaves the
    // remainder negative and therefore never picked by steal(). That is the
    // correct behaviour rather than a special case: a length you do not know
    // cannot be divided.
    add_locked(0, total);
}

Segment* SegmentMap::add_locked(int64_t start, int64_t end) {
    auto seg = std::make_unique<Segment>();
    seg->id = m_next_id++;
    seg->start = start;
    seg->cursor = start;
    seg->end = end;
    Segment* raw = seg.get();
    m_segments.push_back(std::move(seg));
    return raw;
}

std::unique_ptr<SegmentMap> SegmentMap::restore(int64_t total,
                                                const std::vector<SegmentState>& state,
                                                std::string& error) {
    if (state.empty()) {
        error = "no segments in saved state";
        return nullptr;
    }

    // Sort by start so the coverage walk below is a single pass. A sidecar
    // written by this program is already ordered; one that is not has been
    // edited or corrupted, and either way sorting is cheaper than trusting.
    std::vector<SegmentState> sorted = state;
    std::sort(sorted.begin(), sorted.end(),
              [](const SegmentState& a, const SegmentState& b) { return a.start < b.start; });

    // Validate before constructing anything. Resuming from a map with an
    // overlap writes two different byte streams to the same offsets and
    // produces a file that is corrupt in a way no length check catches.
    int64_t expect = 0;
    for (const auto& s : sorted) {
        if (s.start != expect) {
            error = std::format("saved segments are not contiguous: expected a segment "
                                "starting at {}, found one at {}", expect, s.start);
            return nullptr;
        }
        if (s.cursor < s.start || s.cursor > s.end) {
            error = std::format("segment [{}, {}) has an impossible cursor {}",
                                s.start, s.end, s.cursor);
            return nullptr;
        }
        expect = s.end;
    }
    if (total >= 0 && expect != total) {
        error = std::format("saved segments cover {} bytes but the file is {}",
                            expect, total);
        return nullptr;
    }

    auto map = std::unique_ptr<SegmentMap>(new SegmentMap(total));
    {
        std::lock_guard lk(map->m_mutex);
        map->m_segments.clear();
        map->m_next_id = 0;
        for (const auto& s : sorted) map->add_locked(s.start, s.end)->cursor = s.cursor;
    }
    return map;
}

Claim SegmentMap::claim(Segment* seg, int64_t want) {
    if (!seg || want <= 0) return {};
    std::lock_guard lk(m_mutex);

    // An unbounded segment (unknown length) hands out whatever is asked for;
    // only the end of the response can stop it.
    const int64_t available = seg->end < 0 ? want : seg->end - seg->cursor;
    if (available <= 0) return {};

    Claim c;
    c.offset = seg->cursor;
    c.length = std::min(want, available);
    seg->cursor += c.length;
    return c;
}

void SegmentMap::unclaim(Segment* seg, const Claim& c) {
    if (!seg || c.empty()) return;
    std::lock_guard lk(m_mutex);
    // Only the most recent claim can be rolled back. If the cursor has moved on
    // -- which would mean a second claim was taken before the first was written
    // -- rolling back would hand out bytes that are already in flight.
    if (seg->cursor == c.offset + c.length) seg->cursor = c.offset;
    else LOG_WARN("segment {}: stale unclaim of [{}, {}) ignored (cursor is {})",
                  seg->id, c.offset, c.offset + c.length, seg->cursor);
}

Segment* SegmentMap::first() {
    std::lock_guard lk(m_mutex);
    return m_segments.empty() ? nullptr : m_segments.front().get();
}

std::vector<Segment*> SegmentMap::incomplete() {
    std::lock_guard lk(m_mutex);
    std::vector<Segment*> out;
    for (auto& s : m_segments)
        if (s->end < 0 || s->cursor < s->end) out.push_back(s.get());
    // Lowest offset first, so a resumed download reads the file roughly in
    // order and the disk sees something closer to a sequential pattern.
    std::sort(out.begin(), out.end(),
              [](const Segment* a, const Segment* b) { return a->start < b->start; });
    return out;
}

int64_t SegmentMap::remaining_of(const Segment* seg) const {
    if (!seg) return 0;
    std::lock_guard lk(m_mutex);
    return seg->end < 0 ? -1 : seg->end - seg->cursor;
}

Segment* SegmentMap::steal(int64_t min_split) {
    std::lock_guard lk(m_mutex);

    Segment* donor = nullptr;
    int64_t best = 0;
    for (auto& s : m_segments) {
        if (s->end < 0) continue;                 // unknown length: indivisible
        const int64_t rem = s->end - s->cursor;
        if (rem > best) {
            best = rem;
            donor = s.get();
        }
    }

    // Nothing worth splitting. Below 2*min_split the new connection would spend
    // more time on DNS, TCP and TLS than on bytes.
    if (!donor || best < min_split * 2) return nullptr;

    // Everything below the cursor is already claimed by the donor and possibly
    // still being written, so the split point is measured from the cursor and
    // never from the segment's start. Under the same lock as claim(), which is
    // the entire reason this cannot hand out bytes twice.
    const int64_t old_end = donor->end;
    const int64_t mid = donor->cursor + (old_end - donor->cursor) / 2;
    donor->end = mid;

    Segment* thief = add_locked(mid, old_end);
    LOG_DEBUG("split segment {} at {}: it keeps [{}, {}), new segment {} takes [{}, {})",
              donor->id, mid, donor->start, mid, thief->id, mid, old_end);
    return thief;
}

int64_t SegmentMap::downloaded() const {
    std::lock_guard lk(m_mutex);
    int64_t sum = 0;
    for (const auto& s : m_segments) sum += s->cursor - s->start;
    return sum;
}

bool SegmentMap::complete() const {
    std::lock_guard lk(m_mutex);
    if (m_total < 0) return false;  // unknown length: only EOF can say
    for (const auto& s : m_segments)
        if (s->cursor < s->end) return false;
    return true;
}

std::vector<SegmentState> SegmentMap::snapshot_locked() const {
    std::vector<SegmentState> out;
    out.reserve(m_segments.size());
    for (const auto& s : m_segments)
        out.push_back({s->id, s->start, s->cursor, s->end});
    std::sort(out.begin(), out.end(),
              [](const SegmentState& a, const SegmentState& b) { return a.start < b.start; });
    return out;
}

std::vector<SegmentState> SegmentMap::snapshot() const {
    std::lock_guard lk(m_mutex);
    return snapshot_locked();
}

size_t SegmentMap::segment_count() const {
    std::lock_guard lk(m_mutex);
    return m_segments.size();
}

std::string SegmentMap::check_invariants() const {
    std::lock_guard lk(m_mutex);
    const auto segs = snapshot_locked();
    if (segs.empty()) return "no segments";

    int64_t expect = 0;
    for (const auto& s : segs) {
        if (s.start != expect)
            return std::format("gap or overlap: segment starts at {}, expected {}",
                               s.start, expect);
        if (s.cursor < s.start)
            return std::format("segment [{}, {}) has cursor {} before its start",
                               s.start, s.end, s.cursor);
        if (s.end >= 0 && s.cursor > s.end)
            return std::format("segment [{}, {}) has cursor {} past its end",
                               s.start, s.end, s.cursor);
        expect = s.end;
    }
    if (m_total >= 0 && expect != m_total)
        return std::format("segments cover {} bytes, file is {}", expect, m_total);
    return {};
}

}  // namespace siphon::segment
