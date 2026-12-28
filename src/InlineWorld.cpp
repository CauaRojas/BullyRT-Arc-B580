#include "InlineWorld.h"
#include "Common.h"
#include "Config.h"
#include "GameCode.h"

namespace bdx12::inlineworld {

bool Patch(uint8_t* at)
{
    // push eax; push body; push 3 (arguments); push 1 (if); call _vcomp_fork; add esp, 18h
    static const uint8_t known[] = {0x50, 0x68, 0x10, 0x26, 0x40, 0x00, 0x6A, 0x03, 0x6A, 0x01, 0xE8, 0x10, 0x55, 0x47, 0x00, 0x83, 0xC4, 0x18};
    if (!gamecode::Readable(at, sizeof(known)) || memcmp(at, known, sizeof(known)) != 0) return false;
    const uint8_t no = 0;
    return gamecode::Write(at + 9, &no, 1);
}

// The game's own thread, which is the one that runs the region: it is not in it now.
void Install()
{
    static bool done = false;
    if (done || GetConfig().GetInt("Renderer", "InlineWorld", 0) == 0) return;
    done = true;
    if (reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) != 0x400000 || !Patch(reinterpret_cast<uint8_t*>(0x4026C5)))
        BDX_WARN("Inline world: not the code we know; it stays as it is");
    else
        BDX_INFO("Inline world: the game's thread moves the objects itself and waits for no other thread");
}

}
