// Bully: Scholarship Edition (PC, 1.200). The world is drawn by 0x515F50 (twice per frame, same camera); its culler
// MdBullyCullingProcess (vtable 0x91758C) walks the scene in 0x5158A0 and tests every object with:
// 0x515660  IsVisible(planes, object in esi): app-culled flag (+0xA8 bit 0), day/night flags (+0xB0, chosen by
// [0xC675F0]), then the bound sphere (+0x1C centre, +0x28 radius, + 1.0) against six planes.
// 0x515770  Process(object), the NiCullingProcess path: the same six planes with a mask of planes still to test.
// The patches keep the flags and drop only the planes:
// 0x515694  after the flags pass: "mov al, 1 / pop ecx / ret" in place of "fld [esi+28h] / mov ecx, [esp+8] / ..."
// 0x515780  the "jne" into the plane loop becomes two nops: every object goes straight to OnVisible.
//
// Shadow maps: 0x91797C is the slot of MdBullyShadowRenderClick's vtable (0x917964) that holds its render function,
// 0x518C30. That function calls 0x776D80, which walks the scene for the light's view (0x7AB470) and draws what it found.
// 0x518C30 returns at once when the game's own "draw nothing" byte [0x020C823C] is set, so the caller copes with an
// empty pass. Its last act is to clear "needs drawing", bit 4 of the click's byte +0x84: a skipped pass leaves the bit
// set and the map is drawn as soon as the pass is let through again.

//
// World pass: 0x9175DC is the slot of the main view's render function, 0x516090 (one argument). At its end the
// accumulator's FinishAccumulating, 0x515420 in slot 0x917560, sorts what the scene walk found (CRT qsort 0x85E8C0,
// comparator 0x515200, which reads the camera's direction through [0xC675B8]) and calls RenderImmediate, +0x88 of each
// geometry's vtable, with the renderer [0x020E2380]. Then it empties the list and forgets the camera (0x7769A0).

#include "GameCulling.h"

#include <windows.h>
#include <xmmintrin.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace gameculling {
namespace {

struct Patch {
    uintptr_t check;
    uint8_t   expect[9];
    size_t    expectLen;
    uintptr_t write;
    uint8_t   with[4];
    size_t    withLen;
    uint8_t   saved[4];
    bool      applied;
};

Patch g_patches[] = {
    {0x515694, {0xD9, 0x46, 0x28, 0x8B, 0x4C, 0x24, 0x08, 0xDC, 0x05}, 9, 0x515694, {0xB0, 0x01, 0x59, 0xC3}, 4, {}, false},
    {0x51577A, {0x85, 0xC0, 0x89, 0x44, 0x24, 0x04, 0x75, 0x14}, 8, 0x515780, {0x90, 0x90}, 2, {}, false},
};
bool g_active = false;

constexpr uintptr_t kShadowSlot   = 0x91797C;
constexpr uintptr_t kShadowRender = 0x518C30;
constexpr uintptr_t kShadowBackground = 0x38;  // four floats, set to 1 by the constructor 0x518D90

// Bully.exe 1.200, from its PE header.
constexpr DWORD kGameTimeDateStamp = 0x493FEA7E;
constexpr DWORD kGameSizeOfImage   = 0x01CF3000;

struct Known { uintptr_t at; uint8_t bytes[9]; size_t len; };
const Known kShadowCode[] = {
    {kShadowSlot, {0x30, 0x8C, 0x51, 0x00}, 4},
    {kShadowRender, {0x80, 0x3D, 0x3C, 0x82, 0x0C, 0x02, 0x00, 0x56, 0x8B}, 9},
    {0x518C64, {0x80, 0xA6, 0x84, 0x00, 0x00, 0x00, 0xEF, 0x5E, 0xC2}, 9},  // clears "needs drawing", returns
    {0x518DBF, {0x89, 0x46, 0x38, 0x8B, 0x44, 0x24, 0x10, 0x89, 0x4E}, 9},  // stores the background
    {0x776D80, {0x83, 0xEC, 0x10, 0x56, 0x8B, 0xF1, 0x83, 0x7E, 0x58}, 9},
};
std::function<bool(const float*)> g_skipShadowMap;
volatile LONG g_shadowHooked = 0;

// __fastcall with an unused second argument is how a plain function receives a __thiscall.
void __fastcall RenderShadowMap(void* click, void*, void* frameId)
{
    using Method = void(__thiscall*)(void*, void*);
    const auto* background = reinterpret_cast<const float*>(static_cast<const uint8_t*>(click) + kShadowBackground);
    if (g_shadowHooked && g_skipShadowMap(background)) return;
    reinterpret_cast<Method>(kShadowRender)(click, frameId);
}

bool SetSlot(uintptr_t slot, uintptr_t function)
{
    void* const where = reinterpret_cast<void*>(slot);
    DWORD old = 0;
    if (!VirtualProtect(where, sizeof(LONG), PAGE_READWRITE, &old)) return false;
    // In one step: the watchdog may put it back while the game is drawing.
    InterlockedExchange(static_cast<volatile LONG*>(where), static_cast<LONG>(function));
    DWORD tmp = 0;
    VirtualProtect(where, sizeof(LONG), old, &tmp);
    return true;
}

bool SetShadowSlot(uintptr_t function) { return SetSlot(kShadowSlot, function); }

constexpr uintptr_t kWorldSlot = 0x9175DC, kWorldRender = 0x516090;
constexpr uintptr_t kFinishSlot = 0x917560, kFinish = 0x515420;
constexpr uintptr_t kSort = 0x85E8C0, kCompare = 0x515200;
constexpr uintptr_t kSortDirection = 0xC675B8, kRenderer = 0x020E2380;
const Known kWorldCode[] = {
    {kWorldSlot, {0x90, 0x60, 0x51, 0x00}, 4},
    {kFinishSlot, {0x20, 0x54, 0x51, 0x00}, 4},
    {kWorldRender, {0x80, 0x3D, 0x3C, 0x82, 0x0C, 0x02, 0x00, 0x56, 0x8B}, 9},
    {kFinish, {0x83, 0xEC, 0x0C, 0x53, 0x8B, 0x1D, 0x80, 0x23, 0x0E}, 9},
    {0x51545A, {0x68, 0x00, 0x52, 0x51, 0x00, 0x6A, 0x04}, 7},              // the comparator, four bytes an entry
    {0x51548F, {0x8B, 0x11, 0x8B, 0x82, 0x88, 0x00, 0x00, 0x00, 0x53}, 9},  // RenderImmediate(renderer)
    {0x7769A0, {0xC7, 0x41, 0x08, 0x00, 0x00, 0x00, 0x00, 0xC3}, 8},        // forgets the camera
};

enum class WorldMode { Time, Loop, Alternate };
struct WorldLab {
    volatile LONG hooked = 0;
    WorldMode mode = WorldMode::Time;
    FILE*     csv = nullptr;
    double    toMs = 0;
    uint32_t  rows = 0;
    bool      inside = false, own = false;  // the game's thread only, as the rest below
    long long finishTicks = 0, sortTicks = 0;
    uint32_t  objects = 0;
};
WorldLab g_world;

long long Ticks()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

template <typename T>
T& At(void* object, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset); }

void Fetch(const void* at, int lines)
{
    for (int i = 0; i < lines; ++i) _mm_prefetch(static_cast<const char*>(at) + i * 64, _MM_HINT_T0);
}

// 0x515420 again, instruction for instruction in what it does; new are only the fetches, which cannot fault.
void FinishOwn(void* accumulator)
{
    void* const renderer = *reinterpret_cast<void**>(kRenderer);
    if (!renderer) return;
    if (void* camera = At<void*>(accumulator, 0x8)) {
        const float direction[3] = {At<float>(camera, 0x84), At<float>(camera, 0x88), At<float>(camera, 0x8C)};
        *reinterpret_cast<const float* volatile*>(kSortDirection) = direction;
        using Sort = void(__cdecl*)(void*, size_t, size_t, const void*);
        const long long start = Ticks();
        reinterpret_cast<Sort>(kSort)(At<void*>(accumulator, 0x10), At<uint16_t>(accumulator, 0x16), 4, reinterpret_cast<const void*>(kCompare));
        g_world.sortTicks += Ticks() - start;
    }
    // Read again each time, as the game does: a draw may touch the list.
    for (uint32_t i = 0; i < At<uint16_t>(accumulator, 0x16); ++i) {
        void** const list = At<void**>(accumulator, 0x10);
        const uint32_t count = At<uint16_t>(accumulator, 0x16);
        if (i + 6 < count && list[i + 6]) Fetch(list[i + 6], 4);
        if (i + 3 < count && list[i + 3]) {
            void* const next = list[i + 3];
            Fetch(At<void*>(next, 0xC4), 2);  // properties
            Fetch(At<void*>(next, 0xCC), 2);  // vertices and indices
            Fetch(At<void*>(next, 0xD0), 1);  // skin
            Fetch(At<void*>(next, 0xD4), 1);  // shader and its data
        }
        void* const geometry = list[i];
        if (!geometry) continue;
        using Render = void(__thiscall*)(void*, void*);
        (*reinterpret_cast<Render**>(geometry))[0x88 / 4](geometry, renderer);
    }
    for (uint32_t i = 0; i < At<uint16_t>(accumulator, 0x16); ++i) At<void**>(accumulator, 0x10)[i] = nullptr;
    At<uint16_t>(accumulator, 0x16) = 0;
    At<uint16_t>(accumulator, 0x18) = 0;
    At<void*>(accumulator, 0x8) = nullptr;
}

void __fastcall FinishWorld(void* accumulator, void*)
{
    using Method = void(__thiscall*)(void*);
    if (!g_world.hooked || !g_world.inside) return reinterpret_cast<Method>(kFinish)(accumulator);
    g_world.objects += At<uint16_t>(accumulator, 0x16);
    const long long start = Ticks();
    if (g_world.own) FinishOwn(accumulator);
    else reinterpret_cast<Method>(kFinish)(accumulator);
    g_world.finishTicks += Ticks() - start;
}

void __fastcall RenderWorld(void* click, void*, void* frameId)
{
    using Method = void(__thiscall*)(void*, void*);
    const auto real = reinterpret_cast<Method>(kWorldRender);
    if (!g_world.hooked || g_world.inside) return real(click, frameId);
    g_world.own = g_world.mode == WorldMode::Loop || (g_world.mode == WorldMode::Alternate && (g_world.rows / 64) % 2 == 1);
    g_world.finishTicks = g_world.sortTicks = 0;
    g_world.objects = 0;
    ULONG64 before = 0, after = 0;
    QueryThreadCycleTime(GetCurrentThread(), &before);
    const long long start = Ticks();
    g_world.inside = true;
    real(click, frameId);
    g_world.inside = false;
    const double world = (Ticks() - start) * g_world.toMs, finish = g_world.finishTicks * g_world.toMs;
    QueryThreadCycleTime(GetCurrentThread(), &after);
    // The game's own loop does not show its sort: -1.
    fprintf(g_world.csv, "%u,%d,%.4f,%.4f,%.4f,%.4f,%.3f,%u\n", g_world.rows, g_world.own ? 1 : 0, world, world - finish, finish,
            g_world.own ? g_world.sortTicks * g_world.toMs : -1.0, (after - before) / 1e6, g_world.objects);
    if (++g_world.rows % 64 == 0) fflush(g_world.csv);
}

bool Holds(const Known& k)
{
    MEMORY_BASIC_INFORMATION mi = {};
    const void* at = reinterpret_cast<const void*>(k.at);
    return VirtualQuery(at, &mi, sizeof(mi)) && mi.State == MEM_COMMIT && memcmp(at, k.bytes, k.len) == 0;
}

bool Write(uintptr_t at, const uint8_t* bytes, size_t len)
{
    uint8_t* where = reinterpret_cast<uint8_t*>(at);
    DWORD old = 0;
    if (!VirtualProtect(where, len, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(where, bytes, len);
    DWORD tmp = 0;
    VirtualProtect(where, len, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), where, len);
    return true;
}

}

bool DisableFrustum(const std::function<void(const std::string&)>& log)
{
    if (g_active) return true;
    if (reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) != 0x400000) {
        log("game culling: Bully.exe not at its usual base, the game keeps its own culling");
        return false;
    }
    for (const Patch& p : g_patches) {
        MEMORY_BASIC_INFORMATION mi = {};
        const void* at = reinterpret_cast<const void*>(p.check);
        if (!VirtualQuery(at, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || memcmp(at, p.expect, p.expectLen) != 0) {
            char line[160];
            snprintf(line, sizeof(line), "game culling: unknown code at 0x%06X, the game keeps its own culling", static_cast<unsigned>(p.check));
            log(line);
            return false;
        }
    }
    for (Patch& p : g_patches) {
        memcpy(p.saved, reinterpret_cast<const void*>(p.write), p.withLen);
        if (!Write(p.write, p.with, p.withLen)) {
            Restore();
            log("game culling: could not write the game's code, it keeps its own culling");
            return false;
        }
        p.applied = true;
    }
    g_active = true;
    log("game culling: the game's frustum test is off; every loaded object is handed on, RaytracingBridge culls the raster");
    return true;
}

bool HookShadowMaps(std::function<bool(const float*)> skip, const std::function<void(const std::string&)>& log)
{
    if (g_shadowHooked) return true;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (base != 0x400000 || nt->FileHeader.TimeDateStamp != kGameTimeDateStamp || nt->OptionalHeader.SizeOfImage != kGameSizeOfImage) {
        log("game shadow maps: not the known Bully.exe, the game keeps drawing them");
        return false;
    }
    for (const Known& k : kShadowCode) {
        if (Holds(k)) continue;
        char line[160];
        snprintf(line, sizeof(line), "game shadow maps: unknown code at 0x%06X, the game keeps drawing them", static_cast<unsigned>(k.at));
        log(line);
        return false;
    }
    g_skipShadowMap = std::move(skip);
    if (!SetShadowSlot(reinterpret_cast<uintptr_t>(&RenderShadowMap))) {
        log("game shadow maps: could not write the game's table, the game keeps drawing them");
        return false;
    }
    InterlockedExchange(&g_shadowHooked, 1);
    log("game shadow maps: left out while every frame shown is ray traced");
    return true;
}

bool ShadowMapsHooked() { return g_shadowHooked != 0; }

void StartWorldLab(const std::function<void(const std::string&)>& log)
{
    const char* const mode = getenv("ARC_WORLD");
    if (!mode || !getenv("ARC_TEST") || g_world.hooked) return;
    if (strcmp(mode, "time") == 0) g_world.mode = WorldMode::Time;
    else if (strcmp(mode, "loop") == 0) g_world.mode = WorldMode::Loop;
    else if (strcmp(mode, "ab") == 0) g_world.mode = WorldMode::Alternate;
    else return log("world lab: ARC_WORLD must be time, loop or ab");
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (base != 0x400000 || nt->FileHeader.TimeDateStamp != kGameTimeDateStamp || nt->OptionalHeader.SizeOfImage != kGameSizeOfImage)
        return log("world lab: not the known Bully.exe, nothing hooked");
    for (const Known& k : kWorldCode) {
        if (Holds(k)) continue;
        char line[96];
        snprintf(line, sizeof(line), "world lab: unknown code at 0x%06X, nothing hooked", static_cast<unsigned>(k.at));
        return log(line);
    }
    if (!g_world.csv) g_world.csv = fopen("worldloop.csv", "w");
    if (!g_world.csv) return log("world lab: worldloop.csv could not be opened, nothing hooked");
    fprintf(g_world.csv, "frame,own_loop,world_ms,walk_ms,finish_ms,sort_ms,mcycles,objects\n");
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_world.toMs = 1000.0 / static_cast<double>(f.QuadPart);
    if (!SetSlot(kFinishSlot, reinterpret_cast<uintptr_t>(&FinishWorld)) || !SetSlot(kWorldSlot, reinterpret_cast<uintptr_t>(&RenderWorld))) {
        SetSlot(kFinishSlot, kFinish);
        return log("world lab: could not write the game's tables, nothing hooked");
    }
    InterlockedExchange(&g_world.hooked, 1);
    log(std::string("world lab: on, ") + mode);
}

void Restore()
{
    // The flag first: even if the table cannot be written, the game's own function runs from here on.
    if (InterlockedExchange(&g_shadowHooked, 0)) SetShadowSlot(kShadowRender);
    if (InterlockedExchange(&g_world.hooked, 0)) {
        SetSlot(kWorldSlot, kWorldRender);
        SetSlot(kFinishSlot, kFinish);
    }
    for (Patch& p : g_patches) {
        if (p.applied && Write(p.write, p.saved, p.withLen)) p.applied = false;
    }
    g_active = false;
}

bool Active() { return g_active; }

}
