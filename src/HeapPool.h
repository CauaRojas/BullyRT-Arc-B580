#pragma once
#include "Common.h"

// [Renderer] HeapPool=<MB>. D3D9On12 makes a heap of its own for every texture, buffer and upload block: a kernel call to
// allocate, one to map, and a wait until both are done, on the thread that draws. With this the same resources are placed in
// large heaps that a thread of ours makes ahead of time. 0: as before. The resources and what they hold are the same.
// HeapPoolKinds: 1 textures, 2 buffers, 4 upload blocks, added up; default 3. Upload blocks are written by the CPU while the GPU
// reads others next to them, so they are left out unless asked for. HeapPoolReuse=0 never uses a place twice: to tell whether a
// fault comes from using places again; the pool then fills up and the rest is made the old way.
// HeapPoolAhead=<MB>: heaps for so many MB of textures and as many of buffers are made one after the other as soon as D3D9On12 has
// asked for a few of the sort, in the menu, so that a level is loaded into memory that was mapped long before. 0: only when half a
// heap is left. HeapPool limits the sum: give it twice as much and 256 more.
// HeapPoolLog=1 writes heappool.csv (also with HeapPool=0, then it only measures).
namespace bdx12::heappool {

void Install(ID3D12Device* device);
void Shutdown();
// Render thread, once per frame, before Present.
void Frame(uint64_t frame);
// For the report of a lost device, any thread. 0: how full the pool is. Otherwise whether a GPU address is in it.
std::string Describe(uint64_t address);

}
