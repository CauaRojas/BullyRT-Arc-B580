#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>

namespace bdx12::hang {

// [Renderer] HangLog = seconds, 0: off. When the game has handed over no frame for that long, hangs.csv gets what every
// thread of this process is doing: where it is, who called that, which thread has the critical section it waits for, and
// how far the render thread's queue is. Again after two and after four times as long, to tell a slow load from a standstill.
// The frame need not end. Nothing is read from other processes, no priority changes, and until a frame is that late one
// thread wakes four times a second.
//
// While it writes it takes no heap, no loader lock and none of the C library's: any of them may be what everybody waits for.
void Start();

extern std::atomic<ULONGLONG> g_alive;
extern std::atomic<uint32_t>  g_frame;
inline void Alive(uint32_t frame)
{
    g_frame.store(frame, std::memory_order_relaxed);
    g_alive.store(GetTickCount64(), std::memory_order_release);
}

// Writes one line about itself into out and returns its length; must wait for nothing. Null: gone, and no longer called.
using Source = int (*)(void* self, char* out, size_t room);
void SetSource(Source source, void* self);

}
