#pragma once
#include <windows.h>

#include <cstdint>
#include <cstring>

// Changes to the game's code in memory. The file stays as it is, and nothing is written where the code is not the one we know.
namespace bdx12::gamecode {

inline bool Readable(const uint8_t* at, size_t bytes)
{
    MEMORY_BASIC_INFORMATION m = {};
    return VirtualQuery(at, &m, sizeof(m)) && m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           at + bytes <= static_cast<const uint8_t*>(m.BaseAddress) + m.RegionSize;
}

inline bool Write(uint8_t* at, const uint8_t* code, size_t bytes)
{
    DWORD old = 0, unused = 0;
    if (!VirtualProtect(at, bytes, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, code, bytes);
    VirtualProtect(at, bytes, old, &unused);
    FlushInstructionCache(GetCurrentProcess(), at, bytes);
    return true;
}

}
