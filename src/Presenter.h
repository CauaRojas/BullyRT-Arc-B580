#pragma once
#include "Common.h"
#include "LateFlush.h"

// Shows the finished frame through a swap chain of our own, on the queue that rendered it.
//
// D3D9On12 hands its back buffer to the D3D9 runtime, which shows it outside our D3D12 queue. Our queue may still be waiting
// for the bridge then, and a half drawn image reaches the screen. A DXGI present is queued behind that wait, so the order is
// kept on the GPU and the CPU goes on with the next frame. DirectComposition puts the swap chain over the game's window.
//
// [Renderer] OwnPresent = 0: off. 1: the runtime catches up at the end of the frame, then we copy and present.
//                         2: copy and present are spliced in behind the last draw (needs Splice=1; until it is ready, as 1).
namespace bdx12 {

class Presenter {
public:
    static Presenter& Get();

    static int  Mode();
    // False: this frame is not shown and D3D9 must present it.
    bool Show(IDirect3DDevice9* device, HWND window);
    // A frame that is not shown must reach the runtime all the same: the bridge may be waiting for its half of it.
    void Kick(IDirect3DDevice9* device);
    // [Renderer] LateFlush, see LateFlush.h. The render thread at its start, and whenever it has nothing to do.
    void SetIdler() { m_late.SetIdler(); }
    void Idle();
    bool Owes() const { return m_late.Owed(); }
    // Before the bridge is waited for: it may be waiting for the frame before.
    void BeforeHandOff(IDirect3DDevice9* device);
    // After a frame D3D9 has presented: takes our image away, so that the one below is seen.
    void StepAside() { Destroy(); }
    // Before Reset. The last image stays on the screen.
    void ReleaseDeviceObjects();
    void Shutdown() { Destroy(); }
    // Frames shown so far, for the logs.
    uint64_t Shows() const;

private:
    struct Impl;
    bool Create(HWND window, UINT width, UINT height);
    void Destroy();
    bool Fit();
    bool ShowNow(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer);
    bool ShowSpliced(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer);
    void Bound(IDirect3DDevice9* device);
    void Flush(IDirect3DDevice9* device, LateFlush::Why why);
    void Tell();
    void Report(long long start, bool spliced);

    Impl*     m_i = nullptr;
    LateFlush m_late;
    bool  m_visible = false, m_failed = false;
};

}
