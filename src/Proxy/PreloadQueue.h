#pragma once
// The runtime makes the video copy of a managed resource inside the first draw that uses it: a street that comes into view
// pays for all of its textures and buffers in one frame. This asks for the same copy earlier, on the render thread, in the
// time in which that thread has nothing to do. Whatever is drawn before its turn is made by the draw, as always: nothing is
// left out, replaced or late.
//
// [Renderer] PreloadMs = N: at most N ms of a frame. 0: off.
//
// A resource may not be written while it is copied (the runtime notes at the Lock, not at the Unlock, what has to be copied
// again). Every Lock and Unlock of the game is therefore told to the queue, and a Lock waits for a copy under way.
#include "../GpuTrace.h"

#include <d3d9.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace bdx12 {

class PreloadQueue {
public:
    static constexpr uint32_t kSettled = 2;    // frames since the last Lock or Unlock: the other levels are written by then
    static constexpr uint32_t kForget  = 600;  // frames without a Lock: nobody means to fill it
    static constexpr int      kLook    = 64;   // entries looked at before giving up for now

    struct Totals { uint32_t loaded = 0, worked = 0, gone = 0, waiting = 0; double ms = 0, maxMs = 0; };

    void Init(double budgetMs)
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        m_toMs   = 1000.0 / static_cast<double>(f.QuadPart);
        m_budget = budgetMs;
        m_on     = budgetMs > 0;
    }
    bool On() const { return m_on.load(std::memory_order_relaxed); }

    // Any thread, right after it was created.
    void Add(IDirect3DResource9* resource)
    {
        if (!On() || !resource) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!On()) return;  // turned off meanwhile: nobody would let go of it again
        const uint32_t now = m_frame.load(std::memory_order_relaxed);
        if (!m_entries.emplace(resource, Entry{now, 0, false}).second) return;
        resource->AddRef();
        m_order.push_back(resource);
        m_count.store(static_cast<uint32_t>(m_entries.size()), std::memory_order_release);
    }
    // Any thread, before the Lock.
    void Locking(void* resource)
    {
        if (!Any()) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_entries.find(resource);
        if (it == m_entries.end()) return;
        ++it->second.locks;
        it->second.written = true;
        it->second.touched = m_frame.load(std::memory_order_relaxed);
    }
    // Any thread, after the Unlock or a Lock that failed.
    void Unlocked(void* resource)
    {
        if (!Any()) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_entries.find(resource);
        if (it == m_entries.end()) return;
        if (it->second.locks) --it->second.locks;
        it->second.touched = m_frame.load(std::memory_order_relaxed);
    }

    // The render thread, once per frame.
    void NextFrame()
    {
        m_spent = 0;
        m_frame.fetch_add(1, std::memory_order_relaxed);
    }
    // The render thread, when it has nothing else to do. False: nothing more to do now.
    bool Step()
    {
        if (!Any() || m_paused.load(std::memory_order_acquire) || m_spent >= m_budget) return false;
        IDirect3DResource9* done = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_paused.load(std::memory_order_relaxed)) return false;
            const uint32_t now = m_frame.load(std::memory_order_relaxed);
            for (int look = 0; look < kLook && !m_order.empty() && !done; ++look) {
                IDirect3DResource9* const resource = m_order.front();
                m_order.pop_front();
                const Entry& e = m_entries.find(resource)->second;
                resource->AddRef();
                const bool alone = resource->Release() == 1;  // the game has let go of it
                if (alone) {
                    ++m_totals.gone;
                } else if (!e.locks && e.written && now - e.touched >= kSettled) {
                    Load(resource);
                } else if (e.written || now - e.touched < kForget) {
                    m_order.push_back(resource);
                    continue;
                }
                m_entries.erase(resource);
                done = resource;
            }
            m_count.store(static_cast<uint32_t>(m_entries.size()), std::memory_order_release);
        }
        if (done) done->Release();
        return done != nullptr;
    }

    // Lets go of everything; the draws will do the work.
    void Clear()
    {
        std::deque<IDirect3DResource9*> all;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            all.swap(m_order);
            m_entries.clear();
            m_count.store(0, std::memory_order_release);
        }
        for (IDirect3DResource9* r : all) r->Release();
    }
    void TurnOff() { m_on = false; Clear(); }
    // Returns when no copy is under way, and none starts until Resume.
    void Pause()
    {
        m_paused.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_mutex);
    }
    void Resume() { m_paused.store(false, std::memory_order_release); }

    Totals Read()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_totals.waiting = static_cast<uint32_t>(m_entries.size());
        return m_totals;
    }

private:
    struct Entry { uint32_t touched, locks; bool written; };

    bool Any() const { return m_count.load(std::memory_order_acquire) != 0; }

    void Load(IDirect3DResource9* resource)
    {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        resource->PreLoad();
        QueryPerformanceCounter(&b);
        const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * m_toMs;
        m_spent += ms;
        ++m_totals.loaded;
        gputrace::Add(gputrace::Count::Preloaded);
        if (ms > 0.02) ++m_totals.worked;  // less: a draw had been there first
        m_totals.ms += ms;
        if (ms > m_totals.maxMs) m_totals.maxMs = ms;
    }

    std::mutex                          m_mutex;
    std::unordered_map<void*, Entry>    m_entries;
    std::deque<IDirect3DResource9*>     m_order;
    std::atomic<uint32_t>               m_count{0}, m_frame{0};
    std::atomic<bool>                   m_on{false}, m_paused{false};
    double                              m_toMs = 0, m_budget = 0, m_spent = 0;  // the last one is the render thread's
    Totals                              m_totals;
};

}
