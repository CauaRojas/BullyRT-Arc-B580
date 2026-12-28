#pragma once
#include "Common.h"

// Puts our D3D12 work between two D3D9 commands without asking D3D9On12 to catch up first.
//
// UnwrapUnderlyingResource is a full stop: the caller waits until the runtime's worker thread has translated every
// draw issued so far. Here the caller only records its lists and issues a 4x4 StretchRect (the marker). When the worker
// reaches the marker, and so has just recorded everything the game drew before it, it closes and submits the runtime's
// open list, submits our lists with their fences, and lets the runtime go on in a fresh list that starts in the same
// state. The order on the GPU is the one UnwrapUnderlyingResource gives.
namespace bdx12::splice {

// The end of a frame. Both functions are called on the runtime's thread, once the marker is reached: `record` adds to the list
// that goes in there and finds the surface as a copy source, `submitted` runs with that list on the queue. A job that is refused
// or lost gets submitted(false), without the list. `done` is signalled either way.
struct ShowJob {
    void*        self = nullptr;
    bool       (*record)(void* self, ID3D12GraphicsCommandList* list, ID3D12Resource* surface) = nullptr;
    void       (*submitted)(void* self, bool ok) = nullptr;
    ID3D12Fence* done = nullptr;
    uint64_t     doneValue = 0;
};

// Around calls into DXGI: what it records through the patched tables is not the runtime's.
struct Aside {
    Aside();
    ~Aside();
    Aside(const Aside&) = delete;
    Aside& operator=(const Aside&) = delete;
};

bool Install(ID3D12Device* device, ID3D12CommandQueue* queue);
bool Installed();

// How many jobs were posted, and whether those are on the queue.
uint32_t Posted();
bool     Served(uint32_t posted);
// Lists the runtime has submitted by itself so far.
uint32_t Submits();

// Lists of our own that go through the same (patched) table and must be left alone.
void Own(ID3D12GraphicsCommandList* list);

// Render thread only, all of these.
ID3D12Resource*            Pin(IDirect3DResource9* resource);
ID3D12GraphicsCommandList* Begin();
void                       Discard(ID3D12GraphicsCommandList* list);
bool                       Ready(IDirect3DDevice9* device, IDirect3DSurface9* at);
bool                       Post(IDirect3DDevice9* device, IDirect3DSurface9* at, const SpliceJob& job);
void                       Showing(bool on);  // frames are presented by PostShow: the worker may be some frames behind
bool                       PostShow(IDirect3DDevice9* device, IDirect3DSurface9* at, const ShowJob& job);
void                       Settle();
void                       DeviceLost();
void                       Shutdown();

}
