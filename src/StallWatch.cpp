#include "StallWatch.h"
#include "Config.h"

#include <winternl.h>

#include <algorithm>
#include <cstdio>
#include <unordered_map>

namespace bdx12::stallwatch {
namespace {

using PFN_Query = NTSTATUS(NTAPI*)(ULONG, void*, ULONG, ULONG*);
constexpr ULONG    kProcessInformation = 5;
constexpr NTSTATUS kLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);
constexpr DWORD    kEveryMs = 100;
constexpr size_t   kProcesses = 8, kThreads = 6;

// What winternl.h calls Reserved1 in SYSTEM_PROCESS_INFORMATION and SYSTEM_THREAD_INFORMATION.
struct ProcessTimes { LARGE_INTEGER workingSetPrivate; ULONG hardFaults, threadsPeak; ULONGLONG cycles; LARGE_INTEGER create, user, kernel; };
static_assert(sizeof(ProcessTimes) == sizeof(SYSTEM_PROCESS_INFORMATION::Reserved1), "the layout Windows documents by size only");
static_assert(sizeof(void*) != 4 || (sizeof(SYSTEM_PROCESS_INFORMATION) == 0xB8 && sizeof(SYSTEM_THREAD_INFORMATION) == 0x40), "the list is walked by these sizes");

HANDLE g_stop = nullptr, g_thread = nullptr;

struct Use { std::string name; double amount; };

std::string Top(std::vector<Use>& all, size_t count)
{
    count = std::min(count, all.size());
    std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(count), all.end(), [](const Use& a, const Use& b) { return a.amount > b.amount; });
    std::string line;
    for (size_t i = 0; i < count && all[i].amount > 0.0; ++i) {
        char amount[32];
        snprintf(amount, sizeof(amount), "=%.1f", all[i].amount);
        line += (line.empty() ? "" : " ") + all[i].name + amount;
    }
    return line;
}

// Letters, digits and dots only: the line is a csv.
std::string NameOf(const UNICODE_STRING& s, DWORD id)
{
    std::string name;
    for (USHORT i = 0; s.Buffer && i < s.Length / sizeof(wchar_t); ++i) {
        const wchar_t c = s.Buffer[i];
        name += (c > 32 && c < 127 && c != L',' && c != L'"' && c != L'=') ? static_cast<char>(c) : '_';
    }
    return (name.empty() ? std::string("system") : name) + ":" + std::to_string(id);
}

DWORD WINAPI Watch(void*)
{
    const auto query = reinterpret_cast<PFN_Query>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    const std::wstring path = getenv("ARC_TEST") ? std::wstring(L"stalls.csv") : GameDirectory() + L"stalls.csv";
    FILE* file = nullptr;
    if (!query || _wfopen_s(&file, path.c_str(), L"w") != 0 || !file) {
        BDX_WARN("Stall log: stalls.csv cannot be written, or this Windows has no process list");
        return 0;
    }
    // It has to run while everything else fights for the processors.
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) BDX_WARN("Stall log: priority stays (error %lu)", GetLastError());
    fprintf(file, "qpc,interval_ms,idle_mcycles,used_mcycles,query_ms,processes_mcycles,own_threads_ms\n");
    LARGE_INTEGER frequency, last = {};
    QueryPerformanceFrequency(&frequency);
    std::vector<uint64_t> buffer(1u << 17);
    std::unordered_map<uint64_t, uint64_t> before, now;  // process id and start -> cycles; thread id with the top bit -> time
    const DWORD self = GetCurrentProcessId();
    unsigned rows = 0;
    do {
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        ULONG needed = 0;
        NTSTATUS status = query(kProcessInformation, buffer.data(), static_cast<ULONG>(buffer.size() * 8), &needed);
        for (int i = 0; status == kLengthMismatch && i < 4; ++i) {
            buffer.resize(needed / 8 + (1u << 14));
            status = query(kProcessInformation, buffer.data(), static_cast<ULONG>(buffer.size() * 8), &needed);
        }
        QueryPerformanceCounter(&end);
        if (status < 0) {
            BDX_WARN("Stall log: the process list failed (0x%08lX), the log ends", static_cast<unsigned long>(status));
            break;
        }
        std::vector<Use> processes, threads;
        double idle = 0.0, used = 0.0;
        now.clear();
        const auto since = [&](uint64_t key, uint64_t value) {
            now[key] = value;
            const auto it = before.find(key);
            return it != before.end() && value > it->second ? static_cast<double>(value - it->second) : 0.0;
        };
        const auto* at = reinterpret_cast<const uint8_t*>(buffer.data());
        for (;;) {
            const auto& p = *reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
            ProcessTimes times;
            memcpy(&times, p.Reserved1, sizeof(times));
            const DWORD id = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(p.UniqueProcessId));
            const double cycles = since(id, times.cycles) / 1e6;
            if (id == 0) {
                idle = cycles;
            } else {
                used += cycles;
                if (cycles > 0.0) processes.push_back({NameOf(p.ImageName, id), cycles});
            }
            if (id == self) {
                const auto* t = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(&p + 1);
                for (ULONG i = 0; i < p.NumberOfThreads; ++i) {
                    const DWORD tid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(t[i].ClientId.UniqueThread));
                    const uint64_t spent = static_cast<uint64_t>(t[i].Reserved1[0].QuadPart + t[i].Reserved1[1].QuadPart);  // kernel, user
                    const double ms = since(1ull << 63 | tid, spent) / 1e4;
                    if (ms > 0.0) threads.push_back({"T" + std::to_string(tid) + "/p" + std::to_string(t[i].Priority), ms});
                }
            }
            if (!p.NextEntryOffset) break;
            at += p.NextEntryOffset;
        }
        if (last.QuadPart) {
            fprintf(file, "%lld,%.2f,%.1f,%.1f,%.2f,%s,%s\n", start.QuadPart, (start.QuadPart - last.QuadPart) * 1000.0 / frequency.QuadPart, idle, used,
                    (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart, Top(processes, kProcesses).c_str(), Top(threads, kThreads).c_str());
            if (++rows % 50 == 0) fflush(file);
        }
        last = start;
        before.swap(now);
    } while (WaitForSingleObject(g_stop, kEveryMs) == WAIT_TIMEOUT);
    fclose(file);
    return 0;
}

}

void Start()
{
    if (g_thread || GetConfig().GetInt("Renderer", "StallLog", 0) == 0) return;
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stop) g_thread = CreateThread(nullptr, 0, &Watch, nullptr, 0, nullptr);
    if (!g_thread) BDX_WARN("Stall log: no thread (error %lu)", GetLastError());
    else BDX_INFO("Stall log: stalls.csv, every %lu ms", kEveryMs);
}

void Shutdown()
{
    if (!g_thread) return;
    SetEvent(g_stop);
    if (WaitForSingleObject(g_thread, 2000) != WAIT_OBJECT_0) {
        BDX_WARN("Stall log: its thread has not ended");
        return;  // it still uses the event
    }
    CloseHandle(g_thread);
    CloseHandle(g_stop);
    g_thread = g_stop = nullptr;
}

}
