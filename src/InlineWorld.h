#pragma once
#include <cstdint>

namespace bdx12::inlineworld {

// [Renderer] InlineWorld = 1. Six times per frame the game moves a list of objects with OpenMP (Bully.exe 0x4026B0): it
// wakes a thread for each processor, gives each a few objects, and goes on when the last of them is done. All of it is well
// under a millisecond of work. When other programs keep the processors busy, one of those threads gets none for a while,
// and the frame stands still for it: 5 to 16 ms, once 131. With the switch the game's thread does the list itself, by
// OpenMP's own way to say so: the region's if() is false. Same functions, same objects, same order as with one thread.
void Install();

// at: the call's arguments, from `push eax` on. False: something else is there.
bool Patch(uint8_t* at);

}
