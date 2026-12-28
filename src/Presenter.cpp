#include "Presenter.h"
#include "Config.h"
#include "D3D12Context.h"
#include "Display.h"
#include "DeviceRemoved.h"
#include "ExtensionManager.h"
#include "QueueTrace.h"
#include "Splice.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <dcomp.h>

namespace bdx12 {
namespace {

constexpr UINT  kMaxBuffers = 8;
constexpr DWORD kPatienceMs = 250;  // as long as the wait it replaces

long long Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Ms(long long ticks)
{
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / static_cast<double>(f.QuadPart); }();
    return static_cast<double>(ticks) * scale;
}

// Pipelines the runtime compiles while the game runs: a suspect for the long stalls. Only watched with OwnPresentLog=1.
std::atomic<uint32_t>  g_pipelines{0};
std::atomic<long long> g_pipelineTicks{0};
using PFN_CreatePipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
PFN_CreatePipeline     g_createPipeline = nullptr;
HRESULT STDMETHODCALLTYPE HookCreatePipeline(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    const long long start = Now();
    const HRESULT hr = g_createPipeline(device, desc, iid, out);
    g_pipelineTicks += Now() - start;
    ++g_pipelines;
    return hr;
}
void WatchPipelines(ID3D12Device* device)
{
    if (g_createPipeline) return;
    void** const entry = *reinterpret_cast<void***>(device) + 10;
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) {
        BDX_WARN("Own present: pipeline creation cannot be watched (error %lu)", GetLastError());
        return;
    }
    g_createPipeline = reinterpret_cast<PFN_CreatePipeline>(*entry);
    InterlockedExchangePointer(entry, reinterpret_cast<void*>(&HookCreatePipeline));
    VirtualProtect(entry, sizeof(void*), old, &old);
}

}

static bool LateOn()
{
    static const bool on = GetConfig().GetInt("Renderer", "LateFlush", 0) != 0;
    return on;
}

struct Presenter::Impl {
    HWND window = nullptr;
    UINT width = 0, height = 0, buffers = 0;
    LONG clientWidth = 0, clientHeight = 0;
    UINT interval = 0, flags = 0;

    ComPtr<IDXGISwapChain3>           chain;
    ComPtr<ID3D12Resource>            buffer[kMaxBuffers];
    ComPtr<IDCompositionDesktopDevice> composition;
    ComPtr<IDCompositionTarget>       target;
    ComPtr<IDCompositionVisual2>      visual;

    // One value per frame, signalled on the queue behind its present.
    ComPtr<ID3D12Fence> fence;
    HANDLE              event = nullptr;
    uint64_t            next = 0;
    UINT                ahead = 1;  // earlier frames that may still be on their way when Show returns

    ComPtr<IDirect3DTexture9> copy;
    ComPtr<IDirect3DSurface9> copySurface;
    ComPtr<IDirect3DQuery9>   kick;            // under the lock of m_late, as the next one
    IDirect3DDevice9*         device = nullptr;
    uint32_t                  marker = 0;      // splice::Posted() behind the last present

    // One per job on its way (there are never more than 32), for how long it took from the marker to DXGI.
    struct Way { Impl* i; long long posted; uint64_t n; } ways[32] = {};
    std::atomic<long long> wayTicks{0};  // of the last present that got there

    // Written where the present happens, which is the runtime's own thread when spliced.
    std::atomic<HRESULT>   result{S_OK};
    std::atomic<uint32_t>  lost{0};
    std::atomic<bool>      unfit{false};  // the runtime keeps the back buffer in a layout that cannot be copied as it is
    std::atomic<long long> presentTicks{0};

    // Of this frame, for the log.
    long long finishTicks = 0, waitTicks = 0, readyTicks = 0, postTicks = 0, kickTicks = 0;
    long long flushTicksSeen = 0;
    uint32_t  flushesSeen[LateFlush::kWhys] = {}, submitsSeen = 0;
    uint32_t  pipelinesSeen = 0, lostSeen = 0, overruns = 0, stalls = 0;
    long long pipelineTicksSeen = 0, presentTicksSeen = 0, lastEnd = 0;
    FILE*     log = nullptr;
    unsigned  rows = 0;

    // The queue already holds everything that made `from`, which is a copy source here.
    bool Record(ID3D12GraphicsCommandList* list, ID3D12Resource* from)
    {
        ID3D12Resource* const to = buffer[chain->GetCurrentBackBufferIndex()].Get();
        const D3D12_RESOURCE_DESC a = from->GetDesc(), b = to->GetDesc();
        if (a.Width != b.Width || a.Height != b.Height || a.MipLevels != 1 || a.SampleDesc.Count != 1 ||
            (a.Format != DXGI_FORMAT_B8G8R8A8_UNORM && a.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS)) {
            unfit = true;
            return false;
        }
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = to;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1, &barrier);
        list->CopyResource(to, from);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        return true;
    }
    void Present(uint64_t n)
    {
        const long long start = Now();
        const splice::Aside aside;
        const queuetrace::Presenting presenting(n);
        const HRESULT hr = chain->Present(interval, flags);
        presentTicks += Now() - start;
        if (FAILED(hr)) result = hr;
    }

    static bool OnRecord(void* self, ID3D12GraphicsCommandList* list, ID3D12Resource* from) { return static_cast<Way*>(self)->i->Record(list, from); }
    static void OnSubmitted(void* self, bool ok)
    {
        const Way& way = *static_cast<Way*>(self);
        Impl& i = *way.i;
        if (!ok) { ++i.lost; return; }
        i.wayTicks = Now() - way.posted;
        i.Present(way.n);
    }
    // A full stop: the caller waits for the runtime's thread, translates the rest and submits, which also frees memory.
    static HRESULT OnFlush(void* self)
    {
        Impl& i = *static_cast<Impl*>(self);
        HRESULT hr = S_OK;
        if (!i.kick) hr = i.device->CreateQuery(D3DQUERYTYPE_EVENT, &i.kick);
        if (SUCCEEDED(hr)) hr = i.kick->Issue(D3DISSUE_END);
        if (SUCCEEDED(hr)) hr = i.kick->GetData(nullptr, 0, D3DGETDATA_FLUSH);
        if (FAILED(hr)) {
            BDX_WARN("Own present: flush failed: %s", HResultName(hr));
            i.kick.Reset();
        }
        return hr;
    }
};

Presenter& Presenter::Get()
{
    static Presenter* const p = new Presenter;  // never destroyed: nothing here may run while the process unloads
    return *p;
}

int Presenter::Mode()
{
    static const int mode = [] {
        const char* const lab = getenv("ARC_TEST") ? getenv("ARC_OWNPRESENT") : nullptr;
        return std::clamp(lab ? atoi(lab) : GetConfig().GetInt("Renderer", "OwnPresent", 0), 0, 2);
    }();
    return mode;
}

bool Presenter::Create(HWND window, UINT width, UINT height)
{
    D3D12Context& ctx = D3D12Context::Get();
    const Config& c = GetConfig();
    m_i = new Impl;
    Impl& i = *m_i;
    i.window = window;
    i.width  = width;
    i.height = height;
    i.ahead  = static_cast<UINT>(std::clamp(c.GetInt("Renderer", "OwnPresentAhead", 1), 0, 2));
    // Without vsync a newer frame replaces one still waiting for the screen, and with too few buffers the queue would
    // reach the one being shown and stop. More of them delay nothing: `ahead` bounds what is on its way.
    i.buffers = static_cast<UINT>(std::clamp(c.GetInt("Renderer", "OwnPresentBuffers", 5), 3, static_cast<int>(kMaxBuffers)));

    using PFN_CreateDevice = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);
    const HMODULE dll = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createDevice = dll ? reinterpret_cast<PFN_CreateDevice>(reinterpret_cast<void*>(GetProcAddress(dll, "DCompositionCreateDevice2"))) : nullptr;

    const splice::Aside aside;
    const char* step = "DCompositionCreateDevice2";
    HRESULT hr = createDevice ? createDevice(nullptr, IID_PPV_ARGS(&i.composition)) : E_NOINTERFACE;
    ComPtr<IDXGIFactory5> factory;
    if (SUCCEEDED(hr)) { step = "CreateDXGIFactory2"; hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)); }
    if (SUCCEEDED(hr)) {
        BOOL tearing = FALSE;
        if (FAILED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) tearing = FALSE;
        tearing = tearing && !Display::Get().VSync() && c.GetInt("Renderer", "OwnPresentTearing", 0) != 0;
        i.interval = Display::Get().VSync() ? 1 : 0;
        i.flags    = tearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
        DXGI_SWAP_CHAIN_DESC1 d = {};
        d.Width            = width;
        d.Height           = height;
        d.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount      = i.buffers;
        d.Scaling          = DXGI_SCALING_STRETCH;
        d.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode        = DXGI_ALPHA_MODE_IGNORE;
        d.Flags            = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        ComPtr<IDXGISwapChain1> chain;
        step = "CreateSwapChainForComposition";
        hr = factory->CreateSwapChainForComposition(ctx.Queue(), &d, nullptr, &chain);
        if (SUCCEEDED(hr)) hr = chain.As(&i.chain);
    }
    for (UINT b = 0; b < i.buffers && SUCCEEDED(hr); ++b) { step = "GetBuffer"; hr = i.chain->GetBuffer(b, IID_PPV_ARGS(&i.buffer[b])); }
    if (SUCCEEDED(hr)) { step = "CreateFence"; hr = ctx.Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&i.fence)); }
    if (SUCCEEDED(hr)) {
        step = "CreateEvent";
        i.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!i.event) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    // Below child windows (a film player may use one), above everything drawn into the window itself.
    if (SUCCEEDED(hr)) { step = "CreateTargetForHwnd"; hr = i.composition->CreateTargetForHwnd(window, FALSE, &i.target); }
    if (SUCCEEDED(hr)) { step = "CreateVisual"; hr = i.composition->CreateVisual(&i.visual); }
    if (SUCCEEDED(hr)) { step = "SetContent"; hr = i.visual->SetContent(i.chain.Get()); }
    if (SUCCEEDED(hr)) hr = i.visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    if (FAILED(hr)) {
        BDX_ERROR("Own present: %s failed: %s - D3D9 presents, waiting for each frame", step, HResultName(hr));
        Destroy();
        return false;
    }
    if (c.GetInt("Renderer", "OwnPresentLog", 0) != 0) {
        WatchPipelines(ctx.Device());
        const std::wstring path = c.backgroundTest ? std::wstring(L"ownpresent.csv") : GameDirectory() + L"ownpresent.csv";
        if (_wfopen_s(&i.log, path.c_str(), L"a") == 0 && i.log)
            fprintf(i.log, "frame,spliced,frame_ms,finish_ms,wait_ms,present_ms,pipelines,pipeline_ms,behind,lost,ready_ms,post_ms,kick_ms,qpc,"
                           "way_ms,flush_ms,at_once,quiet,idle,before_wait,before_handoff,submits\n");
        else BDX_WARN("Own present: ownpresent.csv cannot be written");
    }
    splice::Showing(Mode() == 2);
    BDX_INFO("Own present: mode %d, %ux%u, %u buffers, %u frame(s) ahead, vsync %u, tearing %s, window %p", Mode(), width, height, i.buffers,
             i.ahead, i.interval, i.flags ? "allowed" : "off", window);
    if (Mode() == 2) BDX_INFO("Own present: the runtime is flushed %s", LateOn() ? "when the render thread is idle or about to wait (LateFlush=1)" : "behind every present (LateFlush=0)");
    return true;
}

void Presenter::Destroy()
{
    if (!m_i) return;
    m_late.Forget([this] { m_i->kick.Reset(); });
    Tell();
    splice::Showing(false);
    splice::Settle();  // a present may still be on its way through the runtime's thread
    if (D3D12Context::Get().IsReady()) D3D12Context::Get().WaitIdle();
    Impl& i = *m_i;
    if (i.target) {
        i.target->SetRoot(nullptr);
        i.composition->Commit();
    }
    if (i.event) CloseHandle(i.event);
    if (i.log) fclose(i.log);
    delete m_i;
    m_i = nullptr;
    m_visible = false;
}

void Presenter::ReleaseDeviceObjects()
{
    if (!m_i) return;
    m_i->copySurface.Reset();
    m_i->copy.Reset();
    m_late.Forget([this] { m_i->kick.Reset(); });
}

// Stretches the image over the window, as D3D9 does.
bool Presenter::Fit()
{
    Impl& i = *m_i;
    RECT r = {};
    if (!GetClientRect(i.window, &r) || r.right <= 0 || r.bottom <= 0) return true;  // minimised
    if (r.right == i.clientWidth && r.bottom == i.clientHeight && m_visible) return true;
    const D2D_MATRIX_3X2_F scale = {{{static_cast<float>(r.right) / static_cast<float>(i.width), 0, 0,
                                      static_cast<float>(r.bottom) / static_cast<float>(i.height), 0, 0}}};
    HRESULT hr = i.visual->SetTransform(scale);
    if (SUCCEEDED(hr) && !m_visible) hr = i.target->SetRoot(i.visual.Get());
    if (SUCCEEDED(hr)) hr = i.composition->Commit();
    if (FAILED(hr)) { BDX_ERROR("Own present: composition failed: %s", HResultName(hr)); return false; }
    i.clientWidth  = r.right;
    i.clientHeight = r.bottom;
    m_visible      = true;
    return true;
}

bool Presenter::ShowNow(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer)
{
    Impl& i = *m_i;
    D3D12Context& ctx = D3D12Context::Get();
    if (!i.copy) {
        HRESULT hr = device->CreateTexture(i.width, i.height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &i.copy, nullptr);
        if (SUCCEEDED(hr)) hr = i.copy->GetSurfaceLevel(0, &i.copySurface);
        if (FAILED(hr)) { BDX_ERROR("Own present: no texture for the frame: %s", HResultName(hr)); i.copy.Reset(); return false; }
    }
    const HRESULT hr = device->StretchRect(backBuffer, nullptr, i.copySurface.Get(), nullptr, D3DTEXF_NONE);
    if (FAILED(hr)) { BDX_ERROR("Own present: StretchRect failed: %s", HResultName(hr)); return false; }
    // The runtime catches up and submits here. From then on no spliced present is left on its way either.
    ComPtr<ID3D12Resource> from;
    if (FAILED(ctx.Unwrap(i.copy.Get(), &from))) return false;
    ID3D12GraphicsCommandList* const list = ctx.BeginCommandList("present");
    bool ok = false;
    if (list) {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource   = from.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        ok = i.Record(list, from.Get());
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        ok = ctx.Execute(list) != 0 && ok;
    }
    if (ok) i.Present(i.next + 1);
    ctx.DeferredRelease(from.Detach());
    ctx.Return(i.copy.Get());
    if (ok) ctx.Queue()->Signal(i.fence.Get(), ++i.next);
    return ok && SUCCEEDED(i.result.load());
}

bool Presenter::ShowSpliced(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer)
{
    Impl& i = *m_i;
    splice::ShowJob job;
    Impl::Way& way = i.ways[splice::Posted() % std::size(i.ways)];
    job.self      = &way;
    job.record    = &Impl::OnRecord;
    job.submitted = &Impl::OnSubmitted;
    job.done      = i.fence.Get();
    job.doneValue = i.next + 1;
    const long long start = Now();
    way = {m_i, start, i.next + 1};
    if (!splice::PostShow(device, backBuffer, job)) return false;
    ++i.next;
    i.marker = splice::Posted();
    i.device = device;
    const long long posted = Now();
    if (!LateOn() || !m_late.Leave(splice::Submits(), &Impl::OnFlush, m_i)) Flush(device, LateOn() ? m_late.Now() : LateFlush::kAtOnce);
    i.postTicks = posted - start;
    i.kickTicks = Now() - posted;
    return true;
}

// Presenting used to send the runtime's thread off with the frame and make it submit its list, which is also when it frees
// memory. This does both, and waits for that thread. If the list stays, the guard in Splice.cpp still makes it submit.
void Presenter::Kick(IDirect3DDevice9* device) { Flush(device, LateFlush::kAtOnce); }
void Presenter::Flush(IDirect3DDevice9* device, LateFlush::Why why)
{
    if (!m_i || Mode() != 2 || !splice::Installed()) return;
    m_i->device = device;
    if (FAILED(m_late.Do(why, &Impl::OnFlush, m_i))) splice::Settle();
}
uint64_t Presenter::Shows() const { return m_i ? m_i->next : 0; }
void Presenter::Idle()
{
    if (!removed::Holding()) m_late.Idle();
}
void Presenter::BeforeHandOff(IDirect3DDevice9* device)
{
    if (m_i && LateOn() && !splice::Served(m_i->marker)) Flush(device, LateFlush::kBeforeHandOff);
}

void Presenter::Tell()
{
    if (!LateOn() || !m_i->next) return;
    BDX_INFO("Own present: %llu frames; flushes: %u idle, %u before waiting for the frame before, %u before a hand-off, %u because the runtime submitted nothing, %u at once",
             m_i->next, m_late.Count(LateFlush::kIdle), m_late.Count(LateFlush::kBeforeWait), m_late.Count(LateFlush::kBeforeHandOff),
             m_late.Count(LateFlush::kQuiet), m_late.Count(LateFlush::kAtOnce));
}

// Keeps the CPU from running away, now that D3D9 no longer does: the frame before this one must be done.
void Presenter::Bound(IDirect3DDevice9* device)
{
    Impl& i = *m_i;
    if (i.next <= i.ahead) return;
    const uint64_t value = i.next - i.ahead;
    if (i.fence->GetCompletedValue() >= value) return;
    // This frame must not sit in the runtime meanwhile, and the one waited for may still do so.
    if (LateOn() && !splice::Served(i.marker)) Flush(device, LateFlush::kBeforeWait);
    if (SUCCEEDED(i.fence->SetEventOnCompletion(value, i.event))) {
        // The event may still be set by a wait that was given up; the value decides.
        const ULONGLONG start = GetTickCount64();
        while (i.fence->GetCompletedValue() < value) {
            const ULONGLONG spent = GetTickCount64() - start;
            if (spent >= kPatienceMs) break;
            WaitForSingleObject(i.event, static_cast<DWORD>(kPatienceMs - spent));
        }
    }
    if (i.fence->GetCompletedValue() >= value) return;
    if (!(++i.overruns & (i.overruns - 1)))
        BDX_WARN("Own present: frame %llu not done after %lu ms, going on (%u times so far)", value, kPatienceMs, i.overruns);
    splice::Settle();  // if its marker got lost, this lets go of it
}

void Presenter::Report(long long start, bool spliced)
{
    Impl& i = *m_i;
    const long long end = Now(), pipelineTicks = g_pipelineTicks, presentTicks = i.presentTicks;
    const uint32_t pipelines = g_pipelines, lost = i.lost;
    const double frame = i.lastEnd ? Ms(end - i.lastEnd) : 0, show = Ms(end - start);
    if (i.lastEnd && show > 100 && i.stalls++ < 64)
        BDX_WARN("Own present: %.0f ms here (finishing %.0f, earlier frame %.0f, DXGI %.0f), %u pipelines compiled meanwhile (%.0f ms)", show,
                 Ms(i.finishTicks), Ms(i.waitTicks), Ms(presentTicks - i.presentTicksSeen), pipelines - i.pipelinesSeen,
                 Ms(pipelineTicks - i.pipelineTicksSeen));
    if (lost != i.lostSeen) BDX_WARN("Own present: %u frame(s) not shown so far, the splice was refused", lost);
    if (i.log && i.lastEnd) {
        fprintf(i.log, "%llu,%d,%.3f,%.3f,%.3f,%.3f,%u,%.3f,%llu,%u,%.3f,%.3f,%.3f,%lld,", i.next, spliced, frame, Ms(i.finishTicks), Ms(i.waitTicks),
                Ms(presentTicks - i.presentTicksSeen), pipelines - i.pipelinesSeen, Ms(pipelineTicks - i.pipelineTicksSeen),
                i.next - (std::min)(i.next, i.fence->GetCompletedValue()), lost, Ms(i.readyTicks), Ms(i.postTicks), Ms(i.kickTicks), end);
        // Since the row before, so what an idle thread did for a frame is in the row of the next one.
        const long long flushTicks = m_late.Ticks();
        const uint32_t submits = splice::Submits();
        fprintf(i.log, "%.3f,%.3f,", Ms(i.wayTicks), Ms(flushTicks - i.flushTicksSeen));
        for (uint32_t w = 0; w < LateFlush::kWhys; ++w) {
            const uint32_t n = m_late.Count(static_cast<LateFlush::Why>(w));
            fprintf(i.log, "%u,", n - i.flushesSeen[w]);
            i.flushesSeen[w] = n;
        }
        fprintf(i.log, "%u\n", submits - i.submitsSeen);
        i.flushTicksSeen = flushTicks;
        i.submitsSeen    = submits;
        if (++i.rows % 60 == 0) fflush(i.log);
    }
    i.lastEnd           = end;
    i.presentTicksSeen  = presentTicks;
    i.pipelinesSeen     = pipelines;
    i.pipelineTicksSeen = pipelineTicks;
    i.lostSeen          = lost;
}

bool Presenter::Show(IDirect3DDevice9* device, HWND window)
{
    if (!Mode() || m_failed || !window) return false;
    D3D12Context& ctx = D3D12Context::Get();
    if (ExtensionManager::Get().GetBackend() != Backend::D3D9On12 || !ctx.IsReady() || !ctx.Device9On12()) return false;
    const long long start = Now();
    ComPtr<IDirect3DSurface9> backBuffer;
    D3DSURFACE_DESC d = {};
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || FAILED(backBuffer->GetDesc(&d))) return false;
    if (d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_X8R8G8B8) {
        BDX_WARN("Own present: back buffer format %d is not supported, D3D9 presents", static_cast<int>(d.Format));
        m_failed = true;
        return false;
    }
    if (m_i && (m_i->window != window || m_i->width != d.Width || m_i->height != d.Height)) Destroy();
    if (!m_i && !Create(window, d.Width, d.Height)) { m_failed = true; return false; }

    // Multisampled and X8 back buffers have to be converted first, which only the other way does.
    const bool canSplice = Mode() == 2 && !m_i->unfit && d.Format == D3DFMT_A8R8G8B8 && d.MultiSampleType == D3DMULTISAMPLE_NONE;
    m_i->postTicks = m_i->kickTicks = 0;
    if (m_late.TakeFailure()) splice::Settle();
    const bool ready = canSplice && splice::Ready(device, backBuffer.Get());
    m_i->readyTicks = Now() - start;
    const bool spliced = ready && ShowSpliced(device, backBuffer.Get());
    const bool ok = (spliced || ShowNow(device, backBuffer.Get())) && SUCCEEDED(m_i->result.load());
    if (!ok) {
        BDX_ERROR("Own present: given up (%s) - D3D9 presents, waiting for each frame", HResultName(m_i->result.load()));
        m_failed = true;  // the caller takes our image away once D3D9 has shown one
        return false;
    }
    m_i->finishTicks = Now() - start;
    const long long waitFrom = Now();
    Bound(device);
    m_i->waitTicks = Now() - waitFrom;
    if (!Fit()) { m_failed = true; return false; }
    Report(start, spliced);
    if (m_i->next % 3600 == 0) Tell();
    return true;
}

}
