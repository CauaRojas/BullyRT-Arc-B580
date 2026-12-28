#pragma once
#include "Common.h"

// D3D9On12 makes textures and buffers without memory behind them. Right before the first list that uses them it asks Windows to
// map them in the background, and the GPU's queue sleeps until that is done. The device losses of December 27 are page faults
// right after the GPU's queue went on after a pause; in run 261 the address belonged to a resource that was alive, while a level
// loaded. That it was one whose mapping had only just been made is likely, not proven.
//
// [Renderer] MemoryGuard=1 turns on what follows, 0 (default) nothing: then no call is hooked. Each can be set by itself:
// MapEarly=3         every resource is mapped as soon as it is made, by a thread of ours, many at a time; the thread that made it
//                    goes on. Before the first list that uses new ones is submitted, the submitting thread waits until all
//                    that was made so far is mapped. From the first frame on, there is no load to be recognized. With MemoryGuard: 3.
//                    2: always too, but by the thread that makes it, which waits each time. 1: like 2, only from the 300th
//                    resource within 60 frames on (v90; run 321 was lost with it before and right after it began). 0: never.
//                    Such a resource stays mapped until it is released, also when D3D9On12 evicts it for not being used; so
//                    nothing more is mapped early while over half of the budget is in use.
// PageWait=<ms>      how long the thread that submits waits at most, so that the queue need not sleep. When the time is over
//                    the queue sleeps as before: the order of things is the same in both cases. With MemoryGuard: 100.
// PageWaitLoad=<ms>  the same while a level loads or much is streamed (kBusy). Not set: as PageWait.
// MemoryLog=1        writes memory.csv, one line per frame. By itself it only measures.
// With Dred on and any of these set, resources get names, and removed.txt tells the history of the one at the fault.
namespace bdx12::memoryguard {

void Install(ID3D12Device* device);  // behind Splice, before the heap pool
void Shutdown();
// While one of these lives, what this thread asks of the device counts as asked by D3D9On12: for the heap pool, which stands in between.
struct Relay {
    Relay();
    ~Relay();
    Relay(const Relay&) = delete;
    Relay& operator=(const Relay&) = delete;
};
// Render thread, once per frame, before Present.
void Frame(uint64_t frame);
// For the report of a lost device, any thread.
std::string Describe();
std::string Describe(const D3D12_DRED_PAGE_FAULT_OUTPUT& fault);  // empty: nothing to say

}
