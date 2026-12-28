#pragma once
#include "Common.h"

// Where a frame's waiting goes, and why a call that hands work to the GPU stands still. Only watches; no fence, signal or flush of its own.
//
// [Renderer] QueueLog = 0: off, nothing is hooked. 1: writes queue.csv.
// [Renderer] QueueLogUs: calls that take at least this long get a line of their own (default 3000).
//
// Lines of queue.csv (all times in ms, clocks in ticks of QueryPerformanceCounter):
//   F  one per frame, written when the render thread has finished its present. frame = idle + cpu + blocked for that thread, so
//      a wait that only moved to another place shows up as the same `blocked`.
//      A flush done while that thread had nothing else to do counts as cpu and blocked, not as idle.
//   P  the DXGI present of a frame, on whatever thread it happens. It belongs to the first F with the same `shows`.
//   S  one slow call: Execute, Signal, Wait, MakeResident or Present, with what the queue did during it.
namespace bdx12::queuetrace {

enum Kind : uint32_t { kExecute, kSignal, kWait, kResident, kPresent, kKinds };

void Install(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIAdapter1* adapter);  // before Splice, whose calls then come here too
bool On();
void Frame(uint64_t frame, uint64_t shows, long long idleTicks, DWORD gameThread);  // render thread
void IdleFrom();  // render thread: from here to IdleTo it only looks for work, its cycles are not `cpu`
void IdleTo();
void Shutdown();

// Around a DXGI present.
struct Presenting {
    explicit Presenting(uint64_t shows);
    ~Presenting();
    Presenting(const Presenting&) = delete;
    Presenting& operator=(const Presenting&) = delete;
private:
    long long m_start = 0;
    ULONG64   m_cycles = 0;
};

}
