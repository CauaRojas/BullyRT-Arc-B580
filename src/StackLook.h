#pragma once
#include <windows.h>

#include <cstdint>

// What a copied stack says. For the spike log and the hang log.
namespace bdx12::stacklook {

// Is there a call right before this address? Code is read directly: the module may have gone.
inline bool AfterCall(uint32_t at)
{
    __try {
        const auto* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(at));
        if (p[-5] == 0xE8) return true;
        for (int n = 2; n <= 7; ++n) {  // FF /2 with each length of address
            if (p[-n] != 0xFF || ((p[1 - n] >> 3) & 7) != 2) continue;
            const int mod = p[1 - n] >> 6, rm = p[1 - n] & 7;
            const int length = 2 + (mod != 3 && rm == 4 ? 1 : 0) + (mod == 1 ? 1 : mod == 2 || (mod == 0 && rm == 5) ? 4 : 0);
            if (length == n || (mod == 0 && rm == 4 && n == 7)) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// If a critical section somebody else owns and `self` may wait for is at `at`: its owner, else 0. `region` is kept
// from call to call.
inline DWORD LockOwner(uint32_t at, DWORD self, MEMORY_BASIC_INFORMATION& region)
{
    if (at < 0x10000 || at % 4 || at > 0xFFFE0000u) return 0;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(region.BaseAddress);
    if (at < begin || at + sizeof(CRITICAL_SECTION) > begin + region.RegionSize)
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(at)), &region, sizeof(region))) { region = {}; return 0; }
    // Never a guard page: reading one would take the guard away from the stack it belongs to.
    if (region.State != MEM_COMMIT || (region.Protect != PAGE_READWRITE && region.Protect != PAGE_WRITECOPY)) return 0;
    CRITICAL_SECTION cs;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(static_cast<uintptr_t>(at)), &cs, sizeof(cs), &got) || got != sizeof(cs)) return 0;
    const DWORD owner = static_cast<DWORD>(reinterpret_cast<uintptr_t>(cs.OwningThread));
    if (cs.LockCount >= -1 || (cs.LockCount & 1) || cs.RecursionCount < 1 || cs.RecursionCount > 1000 || !owner || owner % 4 || owner == self || owner > 0xFFFFFF) return 0;
    return owner;
}

}
