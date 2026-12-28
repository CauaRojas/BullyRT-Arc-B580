#pragma once
#include <cstdint>
#include <vector>

namespace bdx12 {

// The render thread's. Which bytes of which buffers were drawn with, and when, so that bytes nobody has drawn with for a
// while can be written without stopping Direct3D's own worker first (D3DLOCK_NOOVERWRITE).
// A buffer or a range that is not in the table was not drawn with: every draw comes through here.
class BufferUse {
public:
    // More than the frames that can be under way: one in the queue, three with the driver.
    static constexpr uint32_t kFrames = 8;

    void Frame()
    {
        ++m_frame;
        if (m_frame % 256 == 0) Rebuild(m_table.size());
    }
    void Drawn(const void* buffer, uint32_t begin, uint32_t end)
    {
        if (m_table.empty()) m_table.resize(4096);
        Range* r = Find(buffer, begin, end);
        if (!r->buffer) {
            if ((m_used + 1) * 2 > m_table.size()) {
                Rebuild(m_table.size());  // without the old ones
                if ((m_used + 1) * 2 > m_table.size()) Rebuild(m_table.size() * 2);
                r = Find(buffer, begin, end);
            }
            *r = {buffer, begin, end, 0};
            ++m_used;
        }
        r->frame = m_frame;
    }
    // A draw whose buffers are not known: nothing counts as quiet for the next frames.
    void DrawnBlind() { m_blind = m_frame; }
    bool Quiet(const void* buffer, uint32_t begin, uint32_t end) const
    {
        if (m_frame - m_blind < kFrames) return false;
        for (const Range& r : m_table)
            if (r.buffer == buffer && r.begin < end && begin < r.end && m_frame - r.frame < kFrames) return false;
        return true;
    }

private:
    struct Range { const void* buffer = nullptr; uint32_t begin = 0, end = 0, frame = 0; };

    Range* Find(const void* buffer, uint32_t begin, uint32_t end)
    {
        const size_t mask = m_table.size() - 1;
        size_t i = ((static_cast<uint32_t>(reinterpret_cast<uintptr_t>(buffer)) >> 3) * 2654435761u ^ begin * 2246822519u ^ end * 3266489917u) >> 7 & mask;
        while (m_table[i].buffer && (m_table[i].buffer != buffer || m_table[i].begin != begin || m_table[i].end != end)) i = (i + 1) & mask;
        return &m_table[i];
    }
    void Rebuild(size_t size)
    {
        std::vector<Range> old(size);
        old.swap(m_table);
        m_used = 0;
        for (const Range& r : old) {
            if (!r.buffer || m_frame - r.frame >= kFrames) continue;
            *Find(r.buffer, r.begin, r.end) = r;
            ++m_used;
        }
    }

    std::vector<Range> m_table;  // a power of two, at most half full
    size_t   m_used = 0;
    uint32_t m_frame = kFrames, m_blind = 0;
};

}
