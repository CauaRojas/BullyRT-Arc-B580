#include "HangTrace.h"
#include "Common.h"
#include "Config.h"
#include "StackLook.h"

#include <winternl.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace bdx12::hang {

std::atomic<ULONGLONG> g_alive{0};
std::atomic<uint32_t>  g_frame{0};

namespace {

constexpr int      kThreads = 256, kDeep = 64, kWords = 48, kModules = 400;
constexpr uint32_t kStackBytes = 32768;
constexpr int      kSnapshots = 12;
constexpr DWORD    kLookMs = 100;  // between two looks at a thread's cycles

using PFN_NextThread  = NTSTATUS(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes, ULONG flags, HANDLE* next);
using PFN_QueryThread = NTSTATUS(NTAPI*)(HANDLE thread, ULONG what, void* out, ULONG bytes, ULONG* needed);
using PFN_QueryMemory = NTSTATUS(NTAPI*)(HANDLE process, const void* at, ULONG what, void* out, SIZE_T bytes, SIZE_T* needed);
constexpr ULONG kThreadStart = 9, kThreadName = 38, kMappedName = 2;

std::mutex g_sourceMutex;
Source     g_source = nullptr;
void*      g_self = nullptr;

struct Thread { HANDLE handle; DWORD id; ULONG64 before; };
struct Module { uintptr_t begin, end; bool written; };

// All of it before anything hangs.
struct Room {
    HANDLE          file = INVALID_HANDLE_VALUE;
    ULONGLONG       limit = 0;
    double          ms = 0;
    PFN_NextThread  nextThread = nullptr;
    PFN_QueryThread queryThread = nullptr;
    PFN_QueryMemory queryMemory = nullptr;
    Thread   threads[kThreads];
    int      count = 0;
    uint32_t stack[kStackBytes / 4];
    Module   modules[kModules];
    int      moduleCount = 0;
    char     line[8192];
    int      used = 0;
    alignas(8) uint8_t name[2048];
};
Room g_room;

long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

void Put(const char* format, ...)
{
    Room& r = g_room;
    va_list args;
    va_start(args, format);
    const int n = _vsnprintf_s(r.line + r.used, sizeof(r.line) - r.used, _TRUNCATE, format, args);
    va_end(args);
    r.used = n < 0 ? static_cast<int>(sizeof(r.line)) - 1 : r.used + n;
}
void EndLine()
{
    Room& r = g_room;
    r.used = std::min(r.used, static_cast<int>(sizeof(r.line)) - 2);
    r.line[r.used++] = '\n';
    DWORD written = 0;
    WriteFile(r.file, r.line, static_cast<DWORD>(r.used), &written, nullptr);
    r.used = 0;
}
// Letters and digits only: the line is a csv.
void PutName(const UNICODE_STRING& s)
{
    char name[261];
    int n = 0;
    for (USHORT i = 0; s.Buffer && i < s.Length / sizeof(wchar_t) && n < 260; ++i) {
        const wchar_t c = s.Buffer[i];
        name[n++] = c > 32 && c < 127 && c != L',' && c != L'"' ? static_cast<char>(c) : '_';
    }
    name[n] = 0;
    Put("%s", name);
}

// Is there code of a module at this address? Asks the system, not the loader. Remembers the module for its M line.
bool InModule(uint32_t at)
{
    Room& r = g_room;
    if (at < 0x10000) return false;
    for (int i = 0; i < r.moduleCount; ++i) if (at >= r.modules[i].begin + 8 && at < r.modules[i].end) return true;
    MEMORY_BASIC_INFORMATION m = {};
    if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(at)), &m, sizeof(m)) || m.State != MEM_COMMIT || m.Type != MEM_IMAGE ||
        !(m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) || r.moduleCount == kModules) return false;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(m.AllocationBase);
    uintptr_t end = begin;
    for (MEMORY_BASIC_INFORMATION next = {}; VirtualQuery(reinterpret_cast<const void*>(end), &next, sizeof(next)) && next.AllocationBase == m.AllocationBase;)
        end += next.RegionSize;
    r.modules[r.moduleCount++] = {begin, end, false};
    return at >= begin + 8;
}

void CloseThreads()
{
    for (int i = 0; i < g_room.count; ++i) CloseHandle(g_room.threads[i].handle);
    g_room.count = 0;
}
void FindThreads()
{
    Room& r = g_room;
    CloseThreads();
    HANDLE last = nullptr, next = nullptr;
    const ACCESS_MASK access = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION;
    while (r.count < kThreads && r.nextThread(GetCurrentProcess(), last, access, 0, 0, &next) >= 0) {
        Thread& t = r.threads[r.count++];  // all stay open: the walk goes on from the last
        t = {next, GetThreadId(next), 0};
        QueryThreadCycleTime(next, &t.before);
        last = next;
    }
}

// Between SuspendThread and ResumeThread nothing may take a lock: the thread may hold it. Hence only system calls and a copy.
void WriteThread(const Thread& t)
{
    Room& r = g_room;
    ULONG64 cycles = 0;
    QueryThreadCycleTime(t.handle, &cycles);
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    size_t got = 0;
    if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) return;
    const BOOL ok = GetThreadContext(t.handle, &c);
#ifdef _M_IX86
    const uint32_t sp = c.Esp & ~3u;
    MEMORY_BASIC_INFORMATION region;
    if (ok && VirtualQuery(reinterpret_cast<const void*>(sp), &region, sizeof(region)) && region.State == MEM_COMMIT && region.Protect == PAGE_READWRITE) {
        got = std::min<size_t>(reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize - sp, kStackBytes);
        memcpy(r.stack, reinterpret_cast<const void*>(sp), got);
    }
#endif
    ResumeThread(t.handle);

    uint32_t start = 0;
    r.queryThread(t.handle, kThreadStart, &start, sizeof(start), nullptr);
    InModule(start);
    const size_t words = got / 4;
    uint32_t lock = 0;
    DWORD owner = 0;
    MEMORY_BASIC_INFORMATION known = {};
    for (size_t i = 0; i < std::min<size_t>(words, 80) && !owner; ++i) {
        const DWORD who = stacklook::LockOwner(r.stack[i], t.id, known);
        for (int k = 0; who && k < r.count; ++k) if (r.threads[k].id == who) { lock = r.stack[i]; owner = who; }
    }
    uint32_t ip = 0;
#ifdef _M_IX86
    ip = c.Eip;
    InModule(ip);
#endif
    Put("T,%lu,", t.id);
    ULONG needed = 0;
    if (r.queryThread(t.handle, kThreadName, r.name, sizeof(r.name), &needed) >= 0) PutName(*reinterpret_cast<const UNICODE_STRING*>(r.name));
    Put(",%llu,%x,%x,%x,%lu,", cycles - t.before, start, ip, lock, owner);
    int depth = 0;
    for (size_t i = 0; i < words && depth < kDeep; ++i)
        if (InModule(r.stack[i]) && stacklook::AfterCall(r.stack[i])) Put(depth++ ? " %x" : "%x", r.stack[i]);
    EndLine();
    // What it waits for is an argument of the call it is in.
    Put("W,%lu,", t.id);
    for (size_t i = 0; i < std::min<size_t>(words, kWords); ++i) Put(i ? " %x" : "%x", r.stack[i]);
    EndLine();
}

void Snapshot(int number, ULONGLONG late)
{
    Room& r = g_room;
    Put("S,%d,%lld,%llu,%u,", number, Now(), late, g_frame.load());
    {
        std::lock_guard<std::mutex> lock(g_sourceMutex);
        if (g_source) {
            const int n = g_source(g_self, r.line + r.used, 1024);
            r.used += n < 0 ? static_cast<int>(strlen(r.line + r.used)) : n;
        } else Put("no render thread");
    }
    EndLine();
    FindThreads();
    Sleep(kLookMs);
    const DWORD self = GetCurrentThreadId();
    for (int i = 0; i < r.count; ++i) if (r.threads[i].id != self) WriteThread(r.threads[i]);
    CloseThreads();
    for (int i = 0; i < r.moduleCount; ++i) {
        Module& m = r.modules[i];
        if (m.written) continue;
        m.written = true;
        SIZE_T needed = 0;
        Put("M,%zx,%zx,", m.begin, m.end);
        if (r.queryMemory(GetCurrentProcess(), reinterpret_cast<const void*>(m.begin), kMappedName, r.name, sizeof(r.name), &needed) >= 0)
            PutName(*reinterpret_cast<const UNICODE_STRING*>(r.name));
        EndLine();
    }
    Put("E,%d,%lld", number, Now());
    EndLine();
    FlushFileBuffers(r.file);
}

DWORD WINAPI Watch(void*)
{
    ULONGLONG since = g_alive.load();
    int written = 0;
    ULONGLONG next = g_room.limit;
    while (written < kSnapshots) {
        Sleep(250);
        const ULONGLONG alive = g_alive.load(std::memory_order_acquire), now = GetTickCount64();
        if (alive != since) {
            if (next != g_room.limit) {  // it was looked into, and went on
                Put("A,%u,%llu", g_frame.load(), alive - since);
                EndLine();
            }
            since = alive;
            next  = g_room.limit;
        }
        const ULONGLONG late = now > since ? now - since : 0;
        if (late < next || next > g_room.limit * 4) continue;
        Snapshot(++written, late);
        next *= 2;
    }
    return 0;
}

}

void SetSource(Source source, void* self)
{
    std::lock_guard<std::mutex> lock(g_sourceMutex);
    g_source = source;
    g_self   = self;
}

void Start()
{
    static std::once_flag once;
    std::call_once(once, [] {
        const int seconds = GetConfig().GetInt("Renderer", "HangLog", 0);
        if (seconds <= 0) return;
        Room& r = g_room;
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        r.nextThread  = reinterpret_cast<PFN_NextThread>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtGetNextThread")));
        r.queryThread = reinterpret_cast<PFN_QueryThread>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
        r.queryMemory = reinterpret_cast<PFN_QueryMemory>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryVirtualMemory")));
        const std::wstring path = getenv("ARC_TEST") ? std::wstring(L"hangs.csv") : GameDirectory() + L"hangs.csv";
        r.file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!r.nextThread || !r.queryThread || !r.queryMemory || r.file == INVALID_HANDLE_VALUE) {
            BDX_WARN("Hang log: hangs.csv cannot be written, or this Windows has no list of a process's threads");
            return;
        }
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        r.limit = static_cast<ULONGLONG>(std::min(seconds, 3600)) * 1000;
        Put("I,%lld,%lu,%d", f.QuadPart, GetCurrentProcessId(), seconds);
        EndLine();
        g_alive = GetTickCount64();
        // It never ends before the process does: the code has to stay.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<const wchar_t*>(&Watch), &self);
        const HANDLE thread = CreateThread(nullptr, 0, &Watch, nullptr, 0, nullptr);
        if (!thread) { BDX_WARN("Hang log: no thread (error %lu)", GetLastError()); return; }
        CloseHandle(thread);
        BDX_INFO("Hang log: hangs.csv, when no frame comes for %d s", seconds);
    });
}

}
