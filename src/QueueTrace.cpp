#include "QueueTrace.h"
#include "Config.h"

#include <atomic>
#include <intrin.h>

namespace bdx12::queuetrace {
namespace {

constexpr UINT kExecuteSlot = 10, kSignalSlot = 14, kWaitSlot = 15;       // ID3D12CommandQueue
constexpr UINT kMakeResidentSlot = 34, kEnqueueResidentSlot = 50;         // ID3D12Device, ID3D12Device3
const char* const kNames[kKinds] = {"execute", "signal", "wait", "resident", "present"};

long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double Ms(long long ticks)
{
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / static_cast<double>(f.QuadPart); }();
    return static_cast<double>(ticks) * scale;
}
ULONG64 Cycles(HANDLE thread) { ULONG64 c = 0; QueryThreadCycleTime(thread, &c); return c; }

// What the queue was told, in order. The first entry that is not through says what the GPU is at.
enum State : uint32_t { kEmpty, kWorking, kOtherQueue, kPaging, kStates };
struct Op {
    ComPtr<ID3D12Fence> fence;
    uint64_t            value = 0;
    bool                wait = false;
};
constexpr uint32_t kOps = 1024;
SRWLOCK  g_opLock = SRWLOCK_INIT;
Op       g_ops[kOps];
uint32_t g_opHead = 0, g_opTail = 0;  // head: the next to be added
bool     g_unsignalled = false;       // lists went in behind the last signal
std::atomic<ID3D12Fence*> g_paging{nullptr};
std::atomic<uint32_t>     g_dropped{0};

void Note(ID3D12Fence* fence, uint64_t value, bool wait)
{
    AcquireSRWLockExclusive(&g_opLock);
    if (g_opHead - g_opTail < kOps) {
        Op& op = g_ops[g_opHead++ % kOps];
        op.fence = fence;
        op.value = value;
        op.wait  = wait;
    } else ++g_dropped;
    if (!wait) g_unsignalled = false;
    ReleaseSRWLockExclusive(&g_opLock);
}

struct Slow { long long start, end; double cpu; Kind kind; DWORD thread; uint32_t count, pending; };
struct Line { long long start, end, idle; double cpu, workerCpu; uint64_t frame, shows; uint32_t calls[kKinds]; long long ticks[kKinds], longest[kKinds], renderTicks; };
struct Shown { long long at; uint64_t n; };
SRWLOCK g_lineLock = SRWLOCK_INIT;
std::vector<Slow>  g_slow;
std::vector<Line>  g_lines;
std::vector<Shown> g_shown;

std::atomic<uint32_t>  g_calls[kKinds];
std::atomic<long long> g_ticks[kKinds], g_longest[kKinds], g_renderTicks{0};
std::atomic<DWORD>     g_render{0}, g_game{0}, g_workerId{0};
std::atomic<HANDLE>    g_worker{nullptr};
double                 g_cyclesPerMs = 0;
ULONG64                g_idleFrom = 0, g_idleCycles = 0;  // render thread only
long long              g_slowTicks = 0;

using PFN_Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_Fence = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using PFN_Resident = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*);
using PFN_Enqueue = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable* const*, ID3D12Fence*, UINT64);
PFN_Execute  g_execute = nullptr;
PFN_Fence    g_signal = nullptr, g_wait = nullptr;
PFN_Resident g_resident = nullptr;
PFN_Enqueue  g_enqueue = nullptr;

ComPtr<IDXGIAdapter3> g_adapter;
ID3D12CommandQueue*   g_queue = nullptr;
std::atomic<bool>     g_on{false}, g_stop{false};
HANDLE                g_thread = nullptr;
FILE*                 g_file = nullptr;

uint32_t Pending()
{
    AcquireSRWLockShared(&g_opLock);
    const uint32_t n = g_opHead - g_opTail;
    ReleaseSRWLockShared(&g_opLock);
    return n;
}

struct Timed {
    const long long start = Now();
    const ULONG64   cycles = Cycles(GetCurrentThread());
    const uint32_t  pending = Pending();
    void Done(Kind kind, uint32_t count) const;
};
void Finish(Kind kind, uint32_t count, long long start, ULONG64 cycles, uint32_t pending)
{
    const long long end = Now(), took = end - start;
    const DWORD id = GetCurrentThreadId();
    ++g_calls[kind];
    g_ticks[kind] += took;
    long long longest = g_longest[kind].load();
    while (took > longest && !g_longest[kind].compare_exchange_weak(longest, took)) {}
    if (id == g_render) g_renderTicks += took;
    else if (kind == kExecute && g_render && id != g_game && !g_workerId) {
        HANDLE h = nullptr;
        DWORD none = 0;
        if (g_workerId.compare_exchange_strong(none, id) &&
            DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) g_worker = h;
    }
    if (took < g_slowTicks) return;
    const Slow s = {start, end, static_cast<double>(Cycles(GetCurrentThread()) - cycles) / g_cyclesPerMs, kind, id, count, pending};
    AcquireSRWLockExclusive(&g_lineLock);
    if (g_slow.size() < 4096) g_slow.push_back(s);
    ReleaseSRWLockExclusive(&g_lineLock);
}
void Timed::Done(Kind kind, uint32_t count) const { Finish(kind, count, start, cycles, pending); }

void STDMETHODCALLTYPE HookExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    if (!g_on || q != g_queue) return g_execute(q, n, lists);
    const Timed t;
    g_execute(q, n, lists);
    t.Done(kExecute, n);
    AcquireSRWLockExclusive(&g_opLock);
    g_unsignalled = true;
    ReleaseSRWLockExclusive(&g_opLock);
}
HRESULT STDMETHODCALLTYPE HookSignal(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 value)
{
    if (!g_on || q != g_queue) return g_signal(q, fence, value);
    const Timed t;
    const HRESULT hr = g_signal(q, fence, value);
    t.Done(kSignal, 1);
    if (SUCCEEDED(hr)) Note(fence, value, false);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookWait(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 value)
{
    if (!g_on || q != g_queue) return g_wait(q, fence, value);
    const Timed t;
    const HRESULT hr = g_wait(q, fence, value);
    t.Done(kWait, 1);
    if (SUCCEEDED(hr)) Note(fence, value, true);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookResident(ID3D12Device* d, UINT n, ID3D12Pageable* const* objects)
{
    if (!g_on) return g_resident(d, n, objects);
    const Timed t;
    const HRESULT hr = g_resident(d, n, objects);
    t.Done(kResident, n);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookEnqueue(ID3D12Device* d, D3D12_RESIDENCY_FLAGS flags, UINT n, ID3D12Pageable* const* objects, ID3D12Fence* fence, UINT64 value)
{
    if (!g_on) return g_enqueue(d, flags, n, objects, fence, value);
    g_paging = fence;  // only compared
    const Timed t;
    const HRESULT hr = g_enqueue(d, flags, n, objects, fence, value);
    t.Done(kResident, n);
    return hr;
}

// ------------------------------------------------------------------------------------------------ the clock
// Looks at the queue every millisecond. How late it wakes says whether the process got the processor at all.
struct Tick { long long at; float late; uint32_t state, done; };
constexpr uint32_t kTicks = 8192;
Tick     g_tick[kTicks];
uint32_t g_tickCount = 0;

uint32_t Look(uint32_t* done)
{
    // References are given up outside the lock: the last one may free the fence.
    ComPtr<ID3D12Fence> gone[64];
    uint32_t n = 0, state = kEmpty;
    AcquireSRWLockExclusive(&g_opLock);
    while (g_opTail != g_opHead && n < std::size(gone)) {
        Op& op = g_ops[g_opTail % kOps];
        if (op.fence->GetCompletedValue() < op.value) {
            state = !op.wait ? kWorking : op.fence.Get() == g_paging ? kPaging : kOtherQueue;
            break;
        }
        gone[n++].Swap(op.fence);
        ++g_opTail;
    }
    if (state == kEmpty && (g_unsignalled || g_opTail != g_opHead)) state = kWorking;
    ReleaseSRWLockExclusive(&g_opLock);
    *done = n;
    return state;
}

struct Window { double state[kStates]; double late, sinceDone; uint32_t done; };
Window Between(long long from, long long to)
{
    Window w = {};
    long long lastDone = 0, before = to;
    // Backwards. Each look stands for the time up to the next one.
    for (uint32_t k = 0; k < kTicks && k < g_tickCount; ++k) {
        const Tick& t = g_tick[(g_tickCount - 1 - k) % kTicks];
        if (t.at >= to) {
            // The sleep that went past the end covered part of the time asked about. What it found done may be what ended the call.
            if (Ms(t.at - to) < t.late + 1.0) {
                w.late = (std::max)(w.late, static_cast<double>(t.late));
                w.done += t.done;
                if (t.done) lastDone = to;
            }
            continue;
        }
        w.state[t.state] += Ms(before - (std::max)(t.at, from));
        before = (std::max)(t.at, from);
        if (t.at < from) break;
        w.late = (std::max)(w.late, static_cast<double>(t.late));
        w.done += t.done;
        if (t.done && !lastDone) lastDone = t.at;
    }
    w.sinceDone = lastDone ? Ms(to - lastDone) : -1;
    return w;
}

DWORD WINAPI Clock(void*)
{
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
    std::vector<Slow>  slow;
    std::vector<Line>  lines;
    std::vector<Shown> shown;
    long long lastMemory = 0, lastFlush = Now();
    while (!g_stop) {
        const long long slept = Now();
        LARGE_INTEGER due;
        due.QuadPart = -10000;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
        else Sleep(1);
        const long long at = Now();
        Tick& t = g_tick[g_tickCount % kTicks];
        t.at    = at;
        t.late  = static_cast<float>((std::max)(0.0, Ms(at - slept) - 1.0));
        t.state = Look(&t.done);
        ++g_tickCount;
        if (g_adapter && Ms(at - lastMemory) > 50) {
            lastMemory = at;
            g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
        }
        AcquireSRWLockExclusive(&g_lineLock);
        slow.swap(g_slow); lines.swap(g_lines); shown.swap(g_shown);
        ReleaseSRWLockExclusive(&g_lineLock);
        for (const Shown& s : shown) fprintf(g_file, "P,%lld,%llu\n", s.at, s.n);
        for (const Slow& s : slow) {
            const Window w = Between(s.start, s.end);
            const char* const who = s.thread == g_render ? "render" : s.thread == g_game ? "game" : s.thread == g_workerId ? "worker" : "other";
            fprintf(g_file, "S,%lld,%.3f,%s,%s,%u,%.3f,%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%llu,%llu,%llu\n", s.start, Ms(s.end - s.start), kNames[s.kind], who,
                    s.count, s.cpu, s.pending, w.done, w.sinceDone, w.state[kEmpty], w.state[kWorking], w.state[kOtherQueue], w.state[kPaging], w.late,
                    local.CurrentUsage >> 20, local.Budget >> 20, shared.CurrentUsage >> 20);
        }
        for (const Line& l : lines) {
            const Window w = Between(l.start, l.end);
            const double frame = Ms(l.end - l.start), idle = Ms(l.idle);
            fprintf(g_file, "F,%lld,%llu,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f", l.end, l.frame, l.shows, frame, idle, l.cpu, (std::max)(0.0, frame - idle - l.cpu), l.workerCpu,
                    Ms(l.renderTicks));
            for (uint32_t k = 0; k < kKinds; ++k) fprintf(g_file, ",%u,%.3f,%.3f", l.calls[k], Ms(l.ticks[k]), Ms(l.longest[k]));
            fprintf(g_file, ",%.3f,%.3f,%.3f,%.3f,%.3f,%llu,%llu,%llu\n", w.state[kEmpty], w.state[kWorking], w.state[kOtherQueue], w.state[kPaging], w.late,
                    local.CurrentUsage >> 20, local.Budget >> 20, shared.CurrentUsage >> 20);
        }
        slow.clear(); lines.clear(); shown.clear();
        if (Ms(at - lastFlush) > 1000) { lastFlush = at; fflush(g_file); }
    }
    if (timer) CloseHandle(timer);
    return 0;
}

bool Patch(void** entry, void* value, void** old)
{
    DWORD protect = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &protect)) return false;
    *old = *entry;
    InterlockedExchangePointer(entry, value);
    VirtualProtect(entry, sizeof(void*), protect, &protect);
    return true;
}

}

bool On() { return g_on; }

void Install(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIAdapter1* adapter)
{
    const Config& c = GetConfig();
    if (g_queue || c.GetInt("Renderer", "QueueLog", 0) == 0) return;
    const std::wstring path = getenv("ARC_TEST") ? std::wstring(L"queue.csv") : GameDirectory() + L"queue.csv";
    if (_wfopen_s(&g_file, path.c_str(), L"w") != 0 || !g_file) { BDX_WARN("Queue trace: queue.csv cannot be written"); return; }
    if (adapter) adapter->QueryInterface(IID_PPV_ARGS(&g_adapter));
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    g_slowTicks = hz.QuadPart * (std::max)(1, c.GetInt("Renderer", "QueueLogUs", 3000)) / 1000000;
    // Thread cycles count at the rate of the time stamp counter.
    const long long from = Now();
    const unsigned long long stamp = __rdtsc();
    while (Ms(Now() - from) < 5) YieldProcessor();
    const unsigned long long stamps = __rdtsc() - stamp;
    g_cyclesPerMs = static_cast<double>(stamps) / Ms(Now() - from);

    void** const q = *reinterpret_cast<void***>(queue);
    void** const d = *reinterpret_cast<void***>(device);
    ComPtr<ID3D12Device3> device3;
    const bool has3 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device3))) && static_cast<void*>(device3.Get()) == static_cast<void*>(device);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&HookExecute), &self);
    g_queue = queue;
    const bool ok = Patch(&q[kExecuteSlot], reinterpret_cast<void*>(&HookExecute), reinterpret_cast<void**>(&g_execute)) &&
                    Patch(&q[kSignalSlot], reinterpret_cast<void*>(&HookSignal), reinterpret_cast<void**>(&g_signal)) &&
                    Patch(&q[kWaitSlot], reinterpret_cast<void*>(&HookWait), reinterpret_cast<void**>(&g_wait)) &&
                    Patch(&d[kMakeResidentSlot], reinterpret_cast<void*>(&HookResident), reinterpret_cast<void**>(&g_resident)) &&
                    (!has3 || Patch(&d[kEnqueueResidentSlot], reinterpret_cast<void*>(&HookEnqueue), reinterpret_cast<void**>(&g_enqueue)));
    if (!ok) { BDX_WARN("Queue trace: the D3D12 tables cannot be patched"); return; }  // what is patched passes calls on
    fprintf(g_file, "#F,qpc,frame,shows,frame_ms,idle_ms,cpu_ms,blocked_ms,worker_cpu_ms,render_queue_ms");
    for (const char* k : kNames) fprintf(g_file, ",%s_n,%s_ms,%s_max", k, k, k);
    fprintf(g_file, ",gpu_empty,gpu_working,gpu_other_queue,gpu_paging,clock_late,vram_mb,budget_mb,shared_mb\n#P,qpc,shows\n");
    fprintf(g_file, "#S,qpc,ms,call,thread,count,cpu_ms,pending,done,since_done,gpu_empty,gpu_working,gpu_other_queue,gpu_paging,clock_late,vram_mb,budget_mb,shared_mb\n#hz,%lld\n", hz.QuadPart);
    g_on = true;
    g_thread = CreateThread(nullptr, 0, &Clock, nullptr, 0, nullptr);
    if (!g_thread) { g_on = false; BDX_WARN("Queue trace: no thread"); return; }
    BDX_INFO("Queue trace: on, slow calls from %d us (QueueLog=1)", c.GetInt("Renderer", "QueueLogUs", 3000));
}

void Frame(uint64_t frame, uint64_t shows, long long idleTicks, DWORD gameThread)
{
    if (!g_on) return;
    static long long lastEnd = 0;
    static ULONG64 lastCycles = 0, lastWorker = 0;
    g_render = GetCurrentThreadId();
    g_game   = gameThread;
    Line l = {};
    l.start = lastEnd;
    l.end   = Now();
    l.idle  = idleTicks;
    l.frame = frame;
    l.shows = shows;
    const ULONG64 cycles = Cycles(GetCurrentThread()), worker = g_worker.load() ? Cycles(g_worker) : 0;
    l.cpu       = static_cast<double>(cycles - lastCycles - (std::min)(cycles - lastCycles, g_idleCycles)) / g_cyclesPerMs;
    g_idleCycles = 0;
    l.workerCpu = lastWorker ? static_cast<double>(worker - lastWorker) / g_cyclesPerMs : 0;
    for (uint32_t k = 0; k < kKinds; ++k) { l.calls[k] = g_calls[k].exchange(0); l.ticks[k] = g_ticks[k].exchange(0); l.longest[k] = g_longest[k].exchange(0); }
    l.renderTicks = g_renderTicks.exchange(0);
    const bool first = lastEnd == 0;
    lastEnd = l.end; lastCycles = cycles; lastWorker = worker;
    if (first) return;
    AcquireSRWLockExclusive(&g_lineLock);
    if (g_lines.size() < 4096) g_lines.push_back(l);
    ReleaseSRWLockExclusive(&g_lineLock);
}

void IdleFrom() { if (g_on) g_idleFrom = Cycles(GetCurrentThread()); }
void IdleTo()
{
    if (!g_on || !g_idleFrom) return;
    g_idleCycles += Cycles(GetCurrentThread()) - g_idleFrom;
    g_idleFrom = 0;
}

Presenting::Presenting(uint64_t shows)
{
    if (!g_on) return;
    m_cycles = Cycles(GetCurrentThread());
    m_start  = Now();
    const Shown s = {m_start, shows};
    AcquireSRWLockExclusive(&g_lineLock);
    if (g_shown.size() < 4096) g_shown.push_back(s);
    ReleaseSRWLockExclusive(&g_lineLock);
}
Presenting::~Presenting() { if (m_start) Finish(kPresent, 1, m_start, m_cycles, Pending()); }

void Shutdown()
{
    if (!g_on.exchange(false)) return;
    g_stop = true;
    if (WaitForSingleObject(g_thread, 2000) != WAIT_OBJECT_0) return;  // it may still use all of it
    CloseHandle(g_thread);
    if (g_dropped) BDX_WARN("Queue trace: %u signals and waits were not followed", g_dropped.load());
    fclose(g_file);
    AcquireSRWLockExclusive(&g_opLock);
    for (Op& op : g_ops) op.fence.Reset();
    g_opTail = g_opHead;
    ReleaseSRWLockExclusive(&g_opLock);
    g_adapter.Reset();
}

}
