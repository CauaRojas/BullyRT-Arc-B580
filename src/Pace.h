#pragma once
#include "Common.h"

namespace bdx12::pace {

// [Renderer] SmoothThreads = 0: off. 1: the three threads a frame passes through (the game's, ours, the runtime's) go before
//                               ordinary threads, and Windows may not slow the process or its timers down.
//                            2: they are also asked to run on different cores, not on two halves of the same one.
enum class Role : int { Game, Render, Runtime };
// For the calling thread; only the first call of a role does anything. Runtime: only a thread that has no role yet, and only
// once the other two have theirs; a new one is taken again, since the runtime makes another when the device is reset.
void Join(Role role);

// [Renderer] ProcessPriority = 0: as Windows starts it. 1: above normal, 2: high. Raises every thread of the game alike, so
// they keep their order among themselves, over programs in the background. Also keeps Windows from slowing the process down.
void RaiseProcess();

// [Renderer] FramePace = frames per second, 0: off. Holds the game's thread after it has handed a frame over and before it
// starts the next one, so nothing already drawn or read from the player gets older. Returns the ticks spent.
long long Hold();

}
