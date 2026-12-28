#include "Limiter.h"
#include "Common.h"
#include "Config.h"
#include "GameCode.h"

#include <algorithm>
#include <cstring>

namespace bdx12::limiter {
namespace {

long long g_frequency = 0;
long long g_least = 0, g_most = 0, g_margin = 0;  // how long before the frame is due the timer is set to; the first two are its limits
HANDLE    g_timer = nullptr;

// esi:ebx is when the frame is due. The code behind reads the clock again and needs none of eax, ecx, edx.
#ifdef _M_IX86
__declspec(naked) void Stub()
{
    __asm {
        push esi
        push ebx
        call Round
        add esp, 8
        ret
    }
}
#endif

}

void __cdecl Round(uint32_t low, uint32_t high)
{
    const long long target = static_cast<long long>(static_cast<uint64_t>(high) << 32 | low);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const long long sleep = std::min(target - now.QuadPart - g_margin, g_frequency / 10);
    if (sleep > 0) {
        LARGE_INTEGER due;
        due.QuadPart = -(sleep * 10000000 / g_frequency);
        if (due.QuadPart < 0 && SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(g_timer, 200);
            // Where all processors are busy a thread that wakes has to wait for one, for some ms. So it is woken that much
            // sooner from now on. Slowly back again: one quiet frame says little.
            const long long asked = now.QuadPart + sleep;
            QueryPerformanceCounter(&now);
            const long long needed = std::min(g_least + (now.QuadPart - asked) * 5 / 4, g_most);
            g_margin = std::max(needed, g_margin - (g_margin - g_least) / 128);
            return;
        }
    }
    YieldProcessor();
}

bool Patch(uint8_t* at)
{
#ifdef _M_IX86
    static const uint8_t sleeps[8] = {0x6A, 0x01, 0xFF, 0x15, 0x6C, 0xC1, 0x8F, 0x00};  // push 1, call [Sleep]
    static const uint8_t spins[8]  = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};  // SilentPatch
    static const uint8_t behind[11] = {0x8D, 0x4C, 0x24, 0x10, 0x51, 0xFF, 0x15, 0x40, 0xC0, 0x8F, 0x00};  // QueryPerformanceCounter
    if (!gamecode::Readable(at, 8 + sizeof(behind))) return false;
    if ((memcmp(at, sleeps, 8) != 0 && memcmp(at, spins, 8) != 0) || memcmp(at + 8, behind, sizeof(behind)) != 0) return false;
    if (!g_timer) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_frequency = f.QuadPart;
        g_least     = f.QuadPart / 1400;  // the timer is late by up to about half a millisecond
        g_most      = f.QuadPart / 200;
        g_margin    = g_least;
        g_timer     = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!g_timer) return false;  // an ordinary one is late by up to 15 ms
    }
    uint8_t code[8] = {0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t distance = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Stub) - reinterpret_cast<uintptr_t>(at) - 5);
    memcpy(code + 1, &distance, 4);
    return gamecode::Write(at, code, sizeof(code));
#else
    (void)at;
    return false;
#endif
}

// The game's own thread, which is the one that runs the loop: it is not in it now.
void Install()
{
    static bool done = false;
    if (done || GetConfig().GetInt("Renderer", "LimiterSleep", 0) == 0) return;
    done = true;
    if (reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) != 0x400000 || !Patch(reinterpret_cast<uint8_t*>(0x4061C4)))
        BDX_WARN("Frame limiter: not the code we know, or no fine timer; it stays as it is");
    else
        BDX_INFO("Frame limiter: waits on a timer until %.2f ms before the next frame (sooner when the processors are busy), instead of reading the clock all the time", g_margin * 1000.0 / g_frequency);
}

}
