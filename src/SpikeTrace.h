#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>

namespace bdx12::spike {

// [Renderer] SpikeLog = N: says where a long frame went. 0: off, and then nothing below does more than read one flag.
//
// spikeframes.csv: every frame, the time its threads spent inside the calls that make, lock and unlock resources, the page
// faults and the file reads. spikes.csv: for a frame that is still not over after N ms, once per ms, what each thread of
// interest is doing: whether it runs or waits, where, who called that, and which thread holds the lock it waits for. A
// thread is stopped for the time it takes to copy its stack, in such a frame only. For finding stalls; off otherwise.
enum class Kind : int { Create, Lock, Unlock, Queue, Count };

extern std::atomic<bool> g_on;
inline bool On() { return g_on.load(std::memory_order_relaxed); }

void Start(DWORD renderThread);
// The game's thread, where its frame ends and the next begins.
void Frame(uint32_t number);
void Shutdown();

void Add(Kind kind, long long ticks);
class Scope {
public:
    explicit Scope(Kind kind) : m_kind(kind), m_start(On() ? Now() : 0) {}
    ~Scope() { if (m_start) Add(m_kind, Now() - m_start); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    static long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
    Kind      m_kind;
    long long m_start;
};

}
