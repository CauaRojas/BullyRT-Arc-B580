#pragma once
#include "Common.h"

#include <atomic>

// When the runtime is told to hand on what it has recorded, after a frame's present was put into its stream.
//
// Telling it is a full stop: the caller waits for the runtime's worker and then translates the rest itself. Right behind the
// present the worker is usually still busy with the frame, so the render thread lost that time in every frame. It is not needed
// there as long as the render thread goes on: the runtime hands over by itself when its worker is out of work. It is needed
//  - when the render thread runs out of work (then waiting costs nothing), and
//  - before the render thread waits for anything that needs the frame to be on the queue.
//
// [Renderer] LateFlush = 0: right behind every present. 1: as above.
namespace bdx12 {

class LateFlush {
public:
    enum Why : uint32_t { kAtOnce, kQuiet, kIdle, kBeforeWait, kBeforeHandOff, kWhys };
    using Flush = HRESULT (*)(void* self);

    // The thread that promises to call Idle whenever it has nothing to do. Presents from another one are flushed at once.
    void SetIdler() { m_idler = GetCurrentThreadId(); }

    // Behind a present. `submits`: how many lists the runtime has submitted by itself. If none since the present before, which
    // was left alone too, its memory only grows: then not again. False: the caller must flush now.
    bool Leave(uint32_t submits, Flush flush, void* self)
    {
        const bool quiet = m_owed.load() && submits == m_submits;
        m_submits = submits;
        m_quiet   = quiet;
        if (quiet || m_idler.load() != GetCurrentThreadId()) return false;
        AcquireSRWLockExclusive(&m_lock);
        m_flush = flush;
        m_self  = self;
        m_owed  = true;
        ReleaseSRWLockExclusive(&m_lock);
        return true;
    }
    Why Now() const { return m_quiet ? kQuiet : kAtOnce; }

    HRESULT Do(Why why, Flush flush, void* self)
    {
        AcquireSRWLockExclusive(&m_lock);
        const HRESULT hr = Run(why, flush, self);
        ReleaseSRWLockExclusive(&m_lock);
        return hr;
    }
    // The idle thread. The game's thread may be resetting or releasing the device meanwhile: see Forget.
    void Idle()
    {
        if (!m_owed.load(std::memory_order_relaxed)) return;
        AcquireSRWLockExclusive(&m_lock);
        if (m_owed && FAILED(Run(kIdle, m_flush, m_self))) m_failed = true;
        ReleaseSRWLockExclusive(&m_lock);
    }
    bool Owed() const { return m_owed.load(std::memory_order_relaxed); }
    // A flush of the idle thread failed. Whoever presents next deals with it.
    bool TakeFailure() { return m_failed.load(std::memory_order_relaxed) && m_failed.exchange(false); }

    // Before what `self` needs goes away; `release` lets go of it. Afterwards nothing here touches it.
    template <typename F>
    void Forget(F release)
    {
        AcquireSRWLockExclusive(&m_lock);
        m_owed   = false;
        m_failed = false;
        m_self   = nullptr;
        release();
        ReleaseSRWLockExclusive(&m_lock);
    }

    uint32_t  Count(Why why) const { return m_count[why]; }
    long long Ticks() const { return m_ticks; }

private:
    HRESULT Run(Why why, Flush flush, void* self)
    {
        LARGE_INTEGER from, to;
        QueryPerformanceCounter(&from);
        m_owed = false;
        const HRESULT hr = flush(self);
        QueryPerformanceCounter(&to);
        m_ticks += to.QuadPart - from.QuadPart;
        ++m_count[why];
        return hr;
    }

    SRWLOCK                m_lock = SRWLOCK_INIT;  // taken before Direct3D's own lock, never the other way round
    std::atomic<DWORD>     m_idler{0};
    std::atomic<bool>      m_owed{false}, m_failed{false};
    Flush                  m_flush = nullptr;
    void*                  m_self = nullptr;
    uint32_t               m_submits = 0;
    bool                   m_quiet = false;
    std::atomic<uint32_t>  m_count[kWhys] = {};
    std::atomic<long long> m_ticks{0};
};

}
