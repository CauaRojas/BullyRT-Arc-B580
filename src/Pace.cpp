#include "Pace.h"
#include "Config.h"

#include <atomic>
#include <iterator>

namespace bdx12::pace {
namespace {

long long Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
long long Frequency()
{
    static const long long f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return q.QuadPart; }();
    return f;
}

void KeepSpeed()
{
    PROCESS_POWER_THROTTLING_STATE state = {};
    state.Version     = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) return;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;  // Windows 10 knows only this one
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)))
        BDX_WARN("Smooth threads: power throttling cannot be switched off (error %lu)", GetLastError());
}

// The first processor of the n-th core from the end: the first cores also serve most interrupts. -1: not enough cores.
int ProcessorFor(int n)
{
    DWORD size = 0;
    GetLogicalProcessorInformation(nullptr, &size);
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> all(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    DWORD_PTR allowed = 0, system = 0;
    if (all.empty() || !GetLogicalProcessorInformation(all.data(), &size) || !GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system)) return -1;
    all.resize(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    std::vector<int> cores;
    for (const auto& i : all) {
        unsigned long first = 0;
        if (i.Relationship == RelationProcessorCore && _BitScanForward(&first, static_cast<unsigned long>(i.ProcessorMask & allowed))) cores.push_back(static_cast<int>(first));
    }
    return cores.size() < 4 ? -1 : cores[cores.size() - 1 - static_cast<size_t>(n)];
}

}

void RaiseProcess()
{
    static bool done = false;
    if (done) return;
    done = true;
    const int mode = GetConfig().GetInt("Renderer", "ProcessPriority", 0);
    if (mode <= 0) return;
    KeepSpeed();
    const DWORD before = GetPriorityClass(GetCurrentProcess()), wanted = mode == 1 ? ABOVE_NORMAL_PRIORITY_CLASS : HIGH_PRIORITY_CLASS;
    // Never down: somebody may have started it with more.
    const bool already = before == wanted || before == HIGH_PRIORITY_CLASS || before == REALTIME_PRIORITY_CLASS;
    if (!already && !SetPriorityClass(GetCurrentProcess(), wanted)) BDX_WARN("Process priority: stays (error %lu)", GetLastError());
    BDX_INFO("Process priority: class 0x%lX -> 0x%lX", before, GetPriorityClass(GetCurrentProcess()));
}

void Join(Role role)
{
    static const int mode = GetConfig().GetInt("Renderer", "SmoothThreads", 0);
    static std::atomic<bool> joined[3];
    const int n = static_cast<int>(role);
    static thread_local bool mine = false;
    if (mode <= 0 || mine) return;
    if (role == Role::Runtime) {
        if (!joined[static_cast<int>(Role::Game)].load(std::memory_order_relaxed) || !joined[static_cast<int>(Role::Render)].load(std::memory_order_relaxed)) return;
    } else if (joined[n].load(std::memory_order_relaxed) || joined[n].exchange(true)) {
        return;
    }
    mine = true;
    static const bool once = (KeepSpeed(), true);
    (void)once;
    static const char* const names[] = {"game", "render", "runtime"};
    const int before = GetThreadPriority(GetCurrentThread());
    if (before < THREAD_PRIORITY_HIGHEST && !SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
        BDX_WARN("Smooth threads: priority of the %s thread stays (error %lu)", names[n], GetLastError());
    const int processor = mode >= 2 ? ProcessorFor(n) : -1;
    if (processor >= 0 && SetThreadIdealProcessor(GetCurrentThread(), static_cast<DWORD>(processor)) == static_cast<DWORD>(-1))
        BDX_WARN("Smooth threads: no preferred processor for the %s thread (error %lu)", names[n], GetLastError());
    BDX_INFO("Smooth threads: %s thread %lu, priority %d -> %d, preferred processor %d", names[n], GetCurrentThreadId(), before,
             GetThreadPriority(GetCurrentThread()), processor);
}

long long Hold()
{
    static const double rate = GetConfig().GetFloat("Renderer", "FramePace", 0.0f);
    if (!(rate >= 10.0 && rate <= 1000.0)) return 0;
    static bool precise = true;
    static const HANDLE timer = [] {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!t) {
            precise = false;
            t = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
        BDX_INFO("Frame pace: %.2f per second, %s timer. The game's own limit must be higher.", rate, !t ? "no" : precise ? "high resolution" : "ordinary");
        return t;
    }();
    if (!timer) return 0;
    const long long frequency = Frequency(), period = static_cast<long long>(static_cast<double>(frequency) / rate);
    static long long next = 0;
    const long long start = Now();
    next += period;
    // After a stall the grid starts again from here; otherwise a burst of short frames would follow it.
    if (start - next > period / 2 || next - start > period) next = start;
    // The timer is late by up to about half a millisecond, an ordinary one by two; the rest is spun.
    const long long margin = precise ? frequency / 1400 : frequency / 450;
    const long long sleep = next - start - margin;
    if (sleep > 0) {
        LARGE_INTEGER due;
        due.QuadPart = -(sleep * 10000000 / frequency);
        if (due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
    }
    long long now = Now();
    while (now < next) {
        YieldProcessor();
        now = Now();
    }
    return now - start;
}

}
