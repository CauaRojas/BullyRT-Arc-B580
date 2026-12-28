// Offsets inside a block of memory. No graphics here, so that it can be tested by itself.
#pragma once
#include <cstdint>
#include <iterator>
#include <map>

class RangeAllocator {
public:
    static constexpr uint64_t kNone = ~0ull;

    explicit RangeAllocator(uint64_t size = 0) : m_size(size), m_free(size) { if (size) m_ranges.emplace(0, size); }

    // The smallest hole that is large enough. `size` must be a multiple of the alignment every caller of this block uses.
    uint64_t Alloc(uint64_t size)
    {
        auto best = m_ranges.end();
        for (auto it = m_ranges.begin(); it != m_ranges.end(); ++it) {
            if (it->second < size || (best != m_ranges.end() && it->second >= best->second)) continue;
            best = it;
            if (it->second == size) break;
        }
        if (!size || best == m_ranges.end()) return kNone;
        const uint64_t offset = best->first, rest = best->second - size;
        m_ranges.erase(best);
        if (rest) m_ranges.emplace(offset + size, rest);
        m_free -= size;
        return offset;
    }

    void Free(uint64_t offset, uint64_t size)
    {
        m_free += size;
        auto next = m_ranges.lower_bound(offset);
        if (next != m_ranges.begin()) {
            const auto before = std::prev(next);
            if (before->first + before->second == offset) {
                offset = before->first;
                size += before->second;
                m_ranges.erase(before);
            }
        }
        if (next != m_ranges.end() && offset + size == next->first) {
            size += next->second;
            m_ranges.erase(next);
        }
        m_ranges.emplace(offset, size);
    }

    uint64_t Size() const { return m_size; }
    uint64_t FreeBytes() const { return m_free; }
    size_t   Holes() const { return m_ranges.size(); }

private:
    uint64_t m_size, m_free;
    std::map<uint64_t, uint64_t> m_ranges;  // offset -> size, never two that touch
};
