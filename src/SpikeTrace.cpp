#include "SpikeTrace.h"
#include "Common.h"
#include "Config.h"
#include "StackLook.h"

#include <psapi.h>

#include <algorithm>
#include <cstdio>
#include <memory>

namespace bdx12::spike {

std::atomic<bool> g_on{false};

namespace {

constexpr int      kRoles = 3;  // the game's thread, the render thread, any other that makes or fills resources
constexpr int      kKinds = static_cast<int>(Kind::Count);
constexpr int      kWatched = 12;      // threads
constexpr int      kSampleTicks = 80;  // per frame: enough for any hitch, and an end for a loading screen
constexpr int      kDeep = 40;
constexpr uint32_t kStackBytes = 12288;
constexpr uint32_t kMaxSpikes = 1500;
constexpr double   kLongFrame = 1.4;   // times SpikeLog: a frame that ended just after it is no hitch

struct Sum { std::atomic<long long> ticks{0}; std::atomic<uint32_t> count{0}; std::atomic<long long> longest{0}; };
Sum g_sums[kRoles][kKinds];
std::atomic<DWORD> g_game{0}, g_render{0};
std::atomic<DWORD> g_others[6];  // threads seen making resources

struct Row {
    uint32_t  number;
    long long start, end;
    struct { long long ticks, longest; uint32_t count; } sums[kRoles][kKinds];
};
Row                   g_rows[64];
std::atomic<uint32_t> g_written{0}, g_read{0};
std::atomic<uint32_t> g_lost{0};
std::atomic<long long> g_frameStart{0};
std::atomic<uint32_t> g_frameNumber{0};
HANDLE                g_stop = nullptr, g_thread = nullptr;
int                   g_after = 0;

// ---------------------------------------------------------------------------------------------------- the sampler's own
struct Module { uintptr_t begin, end; std::string path; bool written; };
struct Watched { DWORD id = 0; HANDLE handle = nullptr; ULONG64 cycles = 0; const char* name = ""; bool owner = false; };
struct Tick { long long qpc; ULONG64 game, render; DWORD faults; ULONGLONG reads, bytes; };
struct Sample {
    long long qpc; ULONG64 cycles; DWORD id; const char* name; uint32_t ip; uint32_t lock; DWORD owner; int depth; uint32_t stack[kDeep];
};

long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

class Sampler {
public:
    Sampler() : m_samples(kSampleTicks * kWatched), m_ticks(256), m_stack(kStackBytes / 4) {}
    ~Sampler()
    {
        for (Watched& w : m_watched) if (w.handle) CloseHandle(w.handle);
        if (m_frames) fclose(m_frames);
        if (m_spikes) fclose(m_spikes);
    }

    bool Open()
    {
        const std::wstring dir = getenv("ARC_TEST") ? std::wstring() : GameDirectory();
        if (_wfopen_s(&m_frames, (dir + L"spikeframes.csv").c_str(), L"w") != 0 || _wfopen_s(&m_spikes, (dir + L"spikes.csv").c_str(), L"w") != 0) return false;
        fprintf(m_frames, "frame,ms,qpc");
        for (const char* role : {"game", "render", "other"})
            for (const char* kind : {"create", "lock", "unlock", "queue"}) fprintf(m_frames, ",%s_%s_ms,%s_%s_max,%s_%s_n", role, kind, role, kind, role, kind);
        fprintf(m_frames, ",faults,reads,read_kb\n");
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        m_ms = 1000.0 / static_cast<double>(f.QuadPart);
        fprintf(m_spikes, "I,%lld,%lu,%lu\n", f.QuadPart, g_game.load(), g_render.load());
        return true;
    }

    void Turn()
    {
        Threads();
        Count();
        Drain();
        const long long start = g_frameStart.load(std::memory_order_acquire);
        const uint32_t frame = g_frameNumber.load(std::memory_order_relaxed);
        if (!start || m_spikesWritten >= kMaxSpikes) return;
        if (frame != m_frame) {  // Drain may have run just before the frame ended: its samples are still wanted then
            if (m_sampleCount && g_written.load(std::memory_order_acquire) != g_read.load(std::memory_order_relaxed)) return;
            m_frame = frame;
            m_sampleCount = m_sampleTurns = 0;
        }
        if ((Now() - start) * m_ms < g_after || m_sampleTurns >= kSampleTicks) return;
        if (!m_sampleTurns++) {
            Modules();
            for (Watched& w : m_watched) if (w.handle) QueryThreadCycleTime(w.handle, &w.cycles);
        }
        for (int i = 0; i < kWatched; ++i) if (m_watched[i].handle) Take(m_watched[i]);
    }

    void Drain()
    {
        for (uint32_t at = g_read.load(std::memory_order_relaxed); at != g_written.load(std::memory_order_acquire); ++at) {
            const Row row = g_rows[at % std::size(g_rows)];
            g_read.store(at + 1, std::memory_order_release);
            WriteFrame(row);
            if ((row.end - row.start) * m_ms >= g_after * kLongFrame && m_sampleCount && row.number == m_frame) WriteSpike(row);
            if (row.number == m_frame) m_sampleCount = 0;
        }
    }

private:
    bool Add(DWORD id, const char* name, bool owner)
    {
        if (!id || id == GetCurrentThreadId()) return false;
        Watched* room = nullptr;
        for (Watched& w : m_watched) {
            if (w.id == id && w.handle) return true;
            if (!w.handle && !room) room = &w;
        }
        if (!room) for (Watched& w : m_watched) if (w.owner) { room = &w; break; }
        if (!room) return false;
        const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE, FALSE, id);
        if (!h) return false;
        if (GetProcessIdOfThread(h) != GetCurrentProcessId()) { CloseHandle(h); return false; }  // an id used again
        if (room->handle) CloseHandle(room->handle);
        *room = {id, h, 0, name, owner};
        QueryThreadCycleTime(h, &room->cycles);
        return true;
    }

    void Threads()
    {
        const DWORD game = g_game.load();
        if (game != m_game) {
            for (Watched& w : m_watched) if (w.id == m_game && w.handle) w.name = "other";
            m_game = game;
            for (Watched& w : m_watched) if (w.id == game && w.handle) { w.name = "game"; w.owner = false; }
        }
        Add(game, "game", false);
        Add(g_render.load(), "render", false);
        for (const auto& o : g_others) Add(o.load(), "other", false);
        for (Watched& w : m_watched)
            if (w.handle && WaitForSingleObject(w.handle, 0) == WAIT_OBJECT_0) {
                for (auto& o : g_others) { DWORD id = w.id; o.compare_exchange_strong(id, 0); }
                CloseHandle(w.handle);
                w = Watched{};
            }
    }

    void Count()
    {
        Tick& t = m_ticks[m_tickCount++ % m_ticks.size()];
        t = Tick{};
        t.qpc = Now();
        for (Watched& w : m_watched) {
            if (!w.handle) continue;
            if (w.id == m_game) QueryThreadCycleTime(w.handle, &t.game);
            else if (w.id == g_render.load()) QueryThreadCycleTime(w.handle, &t.render);
        }
        PROCESS_MEMORY_COUNTERS pm = {};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm))) t.faults = pm.PageFaultCount;
        IO_COUNTERS io = {};
        if (GetProcessIoCounters(GetCurrentProcess(), &io)) { t.reads = io.ReadOperationCount; t.bytes = io.ReadTransferCount; }
    }

    void Modules()
    {
        HMODULE all[512];
        DWORD bytes = 0;
        if (!EnumProcessModules(GetCurrentProcess(), all, sizeof(all), &bytes)) return;
        const size_t n = std::min<size_t>(bytes / sizeof(HMODULE), std::size(all));
        for (size_t i = 0; i < n; ++i) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(all[i]);
            const auto it = std::lower_bound(m_modules.begin(), m_modules.end(), base, [](const Module& m, uintptr_t b) { return m.begin < b; });
            if (it != m_modules.end() && it->begin == base) continue;
            MODULEINFO info = {};
            wchar_t path[MAX_PATH] = {};
            if (!GetModuleInformation(GetCurrentProcess(), all[i], &info, sizeof(info)) || !GetModuleFileNameExW(GetCurrentProcess(), all[i], path, MAX_PATH)) continue;
            m_modules.insert(it, {base, base + info.SizeOfImage, Narrow(path), false});
        }
    }
    bool InModule(uint32_t at) const
    {
        const auto it = std::upper_bound(m_modules.begin(), m_modules.end(), at, [](uintptr_t a, const Module& m) { return a < m.begin; });
        return it != m_modules.begin() && at >= std::prev(it)->begin + 8 && at < std::prev(it)->end;
    }

    // Between SuspendThread and ResumeThread nothing may take a lock: the thread may hold it. Hence only system calls and a copy.
    void Take(Watched& w)
    {
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        size_t got = 0;
        if (SuspendThread(w.handle) == static_cast<DWORD>(-1)) return;
        const BOOL ok = GetThreadContext(w.handle, &c);
#ifdef _M_IX86
        const uint32_t sp = c.Esp & ~3u;
        MEMORY_BASIC_INFORMATION region;
        if (ok && VirtualQuery(reinterpret_cast<const void*>(sp), &region, sizeof(region)) && region.State == MEM_COMMIT && region.Protect == PAGE_READWRITE) {
            got = std::min<size_t>(reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize - sp, kStackBytes);
            memcpy(m_stack.data(), reinterpret_cast<const void*>(sp), got);
        }
#endif
        ResumeThread(w.handle);
        if (!ok || m_sampleCount >= m_samples.size()) return;
        Sample& s = m_samples[m_sampleCount++];
        s = Sample{};
        s.qpc  = Now();
        s.id   = w.id;
        s.name = w.name;
#ifdef _M_IX86
        s.ip = c.Eip;
#endif
        ULONG64 cycles = 0;
        if (QueryThreadCycleTime(w.handle, &cycles)) { s.cycles = cycles - w.cycles; w.cycles = cycles; }
        const size_t words = got / 4;
        for (size_t i = 0; i < words && s.depth < kDeep; ++i)
            if (InModule(m_stack[i]) && stacklook::AfterCall(m_stack[i])) s.stack[s.depth++] = m_stack[i];
        FindLock(s, std::min<size_t>(words, 80));
        if (s.owner) Add(s.owner, "holder", true);
    }

    // A thread that waits for a critical section has its address near the top of the stack. One that has an owner is it.
    void FindLock(Sample& s, size_t words)
    {
        MEMORY_BASIC_INFORMATION region = {};
        for (size_t i = 0; i < words; ++i) {
            const uint32_t at = m_stack[i];
            const DWORD owner = stacklook::LockOwner(at, s.id, region);
            if (!owner) continue;
            if (!Add(owner, "holder", true)) continue;  // not a thread of ours: only looks like one
            s.lock  = at;
            s.owner = owner;
            return;
        }
    }

    void WriteFrame(const Row& r)
    {
        fprintf(m_frames, "%u,%.3f,%lld", r.number, (r.end - r.start) * m_ms, r.end);
        for (const auto& role : r.sums) for (const auto& s : role) fprintf(m_frames, ",%.3f,%.3f,%u", s.ticks * m_ms, s.longest * m_ms, s.count);
        const Tick& t = m_ticks[(m_tickCount - 1) % m_ticks.size()];  // within a ms of the frame's end
        fprintf(m_frames, ",%lu,%llu,%llu\n", t.faults - m_last.faults, t.reads - m_last.reads, (t.bytes - m_last.bytes) >> 10);
        m_last = t;
        if (r.number % 300 == 0) fflush(m_frames);
    }

    void WriteSpike(const Row& r)
    {
        ++m_spikesWritten;
        for (Module& m : m_modules) if (!m.written) { fprintf(m_spikes, "M,%zx,%zx,%s\n", m.begin, m.end, m.path.c_str()); m.written = true; }
        fprintf(m_spikes, "F,%u,%lld,%lld,%.3f\n", r.number, r.start, r.end, (r.end - r.start) * m_ms);
        const uint32_t have = std::min<uint32_t>(m_tickCount, static_cast<uint32_t>(m_ticks.size()));
        for (uint32_t i = m_tickCount - have; i != m_tickCount; ++i) {
            const Tick& t = m_ticks[i % m_ticks.size()];
            if (t.qpc < r.start - 20 / m_ms || t.qpc > r.end + 3 / m_ms) continue;
            fprintf(m_spikes, "T,%.3f,%llu,%llu,%lu,%llu,%llu\n", (t.qpc - r.start) * m_ms, t.game, t.render, t.faults, t.reads, t.bytes);
        }
        for (uint32_t i = 0; i < m_sampleCount; ++i) {
            const Sample& s = m_samples[i];
            fprintf(m_spikes, "S,%.3f,%s,%lu,%llu,%x,%x,%lu,", (s.qpc - r.start) * m_ms, s.name, s.id, s.cycles, s.ip, s.lock, s.owner);
            for (int k = 0; k < s.depth; ++k) fprintf(m_spikes, "%s%x", k ? " " : "", s.stack[k]);
            fputc('\n', m_spikes);
        }
        fflush(m_spikes);
    }

    std::vector<Sample>   m_samples;
    std::vector<Tick>     m_ticks;
    std::vector<uint32_t> m_stack;
    std::vector<Module>   m_modules;  // by address
    Watched  m_watched[kWatched];
    Tick     m_last = {};
    FILE*    m_frames = nullptr;
    FILE*    m_spikes = nullptr;
    double   m_ms = 0;
    DWORD    m_game = 0;
    uint32_t m_frame = 0, m_sampleCount = 0, m_sampleTurns = 0, m_tickCount = 0, m_spikesWritten = 0;
};

DWORD WINAPI Main(void*)
{
    auto sampler = std::make_unique<Sampler>();
    if (!sampler->Open()) {
        BDX_WARN("Spike log: spikes.csv or spikeframes.csv cannot be written");
        g_on = false;
        return 0;
    }
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) BDX_WARN("Spike log: priority stays (error %lu)", GetLastError());
    // Its own clock: the timer of the process stays as the game set it.
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) BDX_WARN("Spike log: no fine timer (error %lu), looking less often", GetLastError());
    const HANDLE handles[2] = {g_stop, timer};
    for (;;) {
        DWORD r;
        LARGE_INTEGER due;
        due.QuadPart = -10000;  // 1 ms
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) r = WaitForMultipleObjects(2, handles, FALSE, 100);
        else r = WaitForSingleObject(g_stop, 1);
        if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;
        sampler->Turn();
    }
    sampler->Drain();
    if (timer) CloseHandle(timer);
    if (g_lost) BDX_WARN("Spike log: %u frames not written", g_lost.load());
    return 0;
}

}

void Start(DWORD renderThread)
{
    if (g_thread) return;
    const int after = GetConfig().GetInt("Renderer", "SpikeLog", 0);
    if (after <= 0) return;
    g_after  = after;
    g_game   = GetCurrentThreadId();
    g_render = renderThread;
    g_stop   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop) { BDX_WARN("Spike log: no event (error %lu)", GetLastError()); return; }
    g_on     = true;
    g_thread = CreateThread(nullptr, 0, &Main, nullptr, 0, nullptr);
    if (!g_thread) { g_on = false; BDX_WARN("Spike log: no thread (error %lu)", GetLastError()); }
    else BDX_INFO("Spike log: frames that take longer than %d ms are looked into (spikes.csv, spikeframes.csv)", after);
}

void Frame(uint32_t number)
{
    if (!On()) return;
    const long long now = Now(), start = g_frameStart.load(std::memory_order_relaxed);
    g_game.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const uint32_t at = g_written.load(std::memory_order_relaxed);
    const bool room = at - g_read.load(std::memory_order_acquire) < std::size(g_rows);
    Row& row = g_rows[at % std::size(g_rows)];
    if (start && !room) ++g_lost;
    for (int r = 0; r < kRoles; ++r)
        for (int k = 0; k < kKinds; ++k) {
            Sum& s = g_sums[r][k];
            const long long ticks = s.ticks.exchange(0), longest = s.longest.exchange(0);
            const uint32_t count = s.count.exchange(0);
            if (start && room) row.sums[r][k] = {ticks, longest, count};
        }
    if (start && room) {
        row.number = number;
        row.start  = start;
        row.end    = now;
        g_written.store(at + 1, std::memory_order_release);
    }
    g_frameNumber.store(number + 1, std::memory_order_relaxed);
    g_frameStart.store(now, std::memory_order_release);
}

void Add(Kind kind, long long ticks)
{
    const DWORD id = GetCurrentThreadId();
    int role = id == g_game.load(std::memory_order_relaxed) ? 0 : id == g_render.load(std::memory_order_relaxed) ? 1 : 2;
    if (role == 2)
        for (auto& o : g_others) {
            DWORD seen = o.load(std::memory_order_relaxed);
            if (seen == id || (!seen && o.compare_exchange_strong(seen, id)) || seen == id) break;
        }
    Sum& s = g_sums[role][static_cast<int>(kind)];
    s.ticks.fetch_add(ticks, std::memory_order_relaxed);
    s.count.fetch_add(1, std::memory_order_relaxed);
    long long longest = s.longest.load(std::memory_order_relaxed);
    while (ticks > longest && !s.longest.compare_exchange_weak(longest, ticks, std::memory_order_relaxed)) {}
}

void Shutdown()
{
    if (!g_thread) return;
    g_on = false;
    SetEvent(g_stop);
    if (WaitForSingleObject(g_thread, 2000) != WAIT_OBJECT_0) {
        BDX_WARN("Spike log: its thread has not ended");
        return;  // it still uses the event
    }
    CloseHandle(g_thread);
    CloseHandle(g_stop);
    g_thread = g_stop = nullptr;
}

}
