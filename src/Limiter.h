#pragma once
#include <cstdint>

namespace bdx12::limiter {

// [Renderer] LimiterSleep = 1. The game holds its frame rate in a loop that reads the clock until the next frame is due
// (Bully.exe 0x4061C4). It slept a millisecond in each round; SilentPatch takes that out, for exact frame times, and since
// then the game's thread keeps a whole processor busy while it does nothing. When the other processors are busy as well,
// the render thread, Direct3D's and the driver's have one less, and Windows takes a thread that never waits off its
// processor sooner. Here the loop waits on a timer until shortly before the frame is due, and reads the clock for the
// rest: 0.7 ms, or up to 5 when the timer turns out to come late because all processors are busy. When the frame begins stays as it was. The change is in memory only, never in the file, and only where the
// code is one of the two we know.
//
// It saves power and heat on a quiet machine. It is no cure for stutter on a busy one: a thread that slept has to wait for
// a processor like any other, and in tests with all of them busy a few more frames began late, not fewer.
void Install();

// One round of the loop. Returns at once when `target` (performance counter) has passed.
void __cdecl Round(uint32_t low, uint32_t high);
// at: where the round's eight bytes are. False: something else is there.
bool Patch(uint8_t* at);

}
