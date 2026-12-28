#pragma once
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <vector>

namespace bdx12::heappool {

// Who sits where in one heap. Sizes and places in units of 64 KB.
class HeapSlots {
public:
    explicit HeapSlots(uint32_t size) : m_size(size), m_free(size) { m_gaps[0] = size; }

    // The smallest gap that is large enough.
    std::optional<uint32_t> Take(uint32_t count)
    {
        auto best = m_gaps.end();
        for (auto it = m_gaps.begin(); it != m_gaps.end(); ++it)
            if (it->second >= count && (best == m_gaps.end() || it->second < best->second)) best = it;
        if (!count || best == m_gaps.end()) return std::nullopt;
        const uint32_t at = best->first, left = best->second - count;
        m_gaps.erase(best);
        if (left) m_gaps[at + count] = left;
        m_free -= count;
        return at;
    }
    void Give(uint32_t at, uint32_t count)
    {
        m_free += count;
        auto next = m_gaps.lower_bound(at);
        if (next != m_gaps.begin()) {
            const auto before = std::prev(next);
            if (before->first + before->second == at) {
                at = before->first;
                count += before->second;
                m_gaps.erase(before);
            }
        }
        if (next != m_gaps.end() && next->first == at + count) {
            count += next->second;
            m_gaps.erase(next);
        }
        m_gaps[at] = count;
    }
    uint32_t Free() const { return m_free; }
    uint32_t Size() const { return m_size; }
    size_t   Gaps() const { return m_gaps.size(); }

private:
    uint32_t m_size, m_free;
    std::map<uint32_t, uint32_t> m_gaps;
};

}
