#include "FramePipeline.h"
#include "Config.h"
#include "D3D12Context.h"
#include "ExtensionManager.h"
#include "Presenter.h"
#include "Splice.h"

#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace bdx12 {

namespace {
void SaveScreenshot(IDirect3DDevice9* device, IDirect3DSurface9* bb, const D3DSURFACE_DESC& desc, uint64_t frame)
{
    if (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8) {
        BDX_WARN("Screenshot: unsupported back buffer format %d", desc.Format);
        return;
    }
    // GetRenderTargetData requires a single-sample source, even for NONMASKABLE.
    ComPtr<IDirect3DSurface9> resolved, sys;
    if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        if (FAILED(device->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr)) ||
            FAILED(device->StretchRect(bb, nullptr, resolved.Get(), nullptr, D3DTEXF_NONE))) {
            BDX_WARN("Screenshot: could not resolve multisampled frame");
            return;
        }
        bb = resolved.Get();
    }
    if (FAILED(device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) ||
        FAILED(device->GetRenderTargetData(bb, sys.Get())))
        return;
    D3DLOCKED_RECT lr = {};
    if (FAILED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return;

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::wstring dir = GameDirectory() + L"BullyDX12\\screenshots";
    CreateDirectoryW((GameDirectory() + L"BullyDX12").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[64];
    swprintf_s(name, L"\\frame_%06llu.png", static_cast<unsigned long long>(frame));
    const std::wstring path = dir + name;

    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
              SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
              SUCCEEDED(fr->SetSize(desc.Width, desc.Height));
    // WIC's PNG encoder can silently negotiate 24bpp when given 32bpp BGR.
    // Drop the unused alpha channel explicitly so each row has the right stride.
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    const UINT stride = desc.Width * 3;
    std::vector<BYTE> pixels(stride * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y) {
        const BYTE* row = static_cast<const BYTE*>(lr.pBits) + y * lr.Pitch;
        for (UINT x = 0; x < desc.Width; ++x)
            memcpy(pixels.data() + y * stride + x * 3, row + x * 4, 3);
    }
    ok = ok && SUCCEEDED(fr->SetPixelFormat(&fmt)) && fmt == GUID_WICPixelFormat24bppBGR &&
         SUCCEEDED(fr->WritePixels(desc.Height, stride, stride * desc.Height, pixels.data())) &&
         SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    sys->UnlockRect();
    fr.Reset(); enc.Reset(); stream.Reset(); wic.Reset();
    if (SUCCEEDED(coHr)) CoUninitialize();
    if (ok) BDX_INFO("Screenshot saved: %s", Narrow(path).c_str());
    else    BDX_WARN("Screenshot failed: %s", Narrow(path).c_str());
}

// Lab only: ARC_TEST and ARC_SUBMIT. pipeline.csv gets the milliseconds of every step of a post-processing pass.
struct PipelineLab {
    enum Step { kUnwrapInput, kUnwrapOutput, kRecord, kExecute, kReturn, kSteps };
    FILE*         file = nullptr;
    LARGE_INTEGER frequency = {}, last = {};
    double        ms[kSteps] = {};
    PipelineLab()
    {
        if (!getenv("ARC_TEST") || !getenv("ARC_SUBMIT")) return;
        file = fopen("pipeline.csv", "w");
        QueryPerformanceFrequency(&frequency);
        if (file) fprintf(file, "frame,pass,unwrap_input,unwrap_output,record,execute,return\n");
    }
    void Begin()
    {
        if (!file) return;
        for (double& v : ms) v = 0;
        QueryPerformanceCounter(&last);
    }
    void Done(Step step)
    {
        if (!file) return;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        ms[step] = (now.QuadPart - last.QuadPart) * 1000.0 / frequency.QuadPart;
        last = now;
    }
    void Row(uint64_t frame, size_t pass)
    {
        if (!file) return;
        fprintf(file, "%llu,%zu", static_cast<unsigned long long>(frame), pass);
        for (double v : ms) fprintf(file, ",%.4f", v);
        fputc('\n', file);
        if (frame % 60 == 0) fflush(file);
    }
};

bool IsScreenshotFrame(uint64_t frame)
{
    static const std::wstring request = GameDirectory() + L"BullyDX12\\screenshot.request";
    if (GetConfig().backgroundTest && (frame % 16) == 0 &&
        GetFileAttributesW(request.c_str()) != INVALID_FILE_ATTRIBUTES && DeleteFileW(request.c_str())) return true;
    static const std::vector<uint64_t> frames = [] {
        std::vector<uint64_t> v;
        const std::wstring list = GetConfig().GetString("Debug", "ScreenshotFrames", L"");
        const wchar_t* p = list.c_str();
        while (*p) {
            wchar_t* end = nullptr;
            const unsigned long long n = wcstoull(p, &end, 10);
            if (end == p) { ++p; continue; }
            v.push_back(n);
            p = end;
        }
        return v;
    }();
    for (uint64_t f : frames) if (f == frame) return true;
    return false;
}
}

FramePipeline& FramePipeline::Get()
{
    static FramePipeline s;
    return s;
}

void FramePipeline::ReleaseDeviceObjects()
{
    m_presentFence.Reset();
    m_fenceFailed = false;
    for (int i = 0; i < 2; ++i) {
        m_surfaces[i].Reset();
        m_targets[i].Reset();
    }
    m_width = m_height = 0;
    m_failed = false;
}

bool FramePipeline::EnsureTargets(IDirect3DDevice9* device, UINT width, UINT height)
{
    if (m_targets[0] && m_width == width && m_height == height) return true;
    ReleaseDeviceObjects();
    for (int i = 0; i < 2; ++i) {
        HRESULT hr = device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                           &m_targets[i], nullptr);
        if (SUCCEEDED(hr)) hr = m_targets[i]->GetSurfaceLevel(0, &m_surfaces[i]);
        if (FAILED(hr)) {
            BDX_ERROR("Post-process target creation failed (%ux%u): %s", width, height, HResultName(hr));
            ReleaseDeviceObjects();
            return false;
        }
    }
    m_width  = width;
    m_height = height;
    BDX_INFO("Post-process targets created: %ux%u", width, height);
    return true;
}

bool FramePipeline::RunPass(size_t passIndex, IDirect3DTexture9* in, IDirect3DTexture9* out, UINT w, UINT h, float dt)
{
    D3D12Context& ctx = D3D12Context::Get();
    static PipelineLab lab;
    lab.Begin();

    ComPtr<ID3D12Resource> in12, out12;
    if (FAILED(ctx.Unwrap(in, &in12))) return false;
    lab.Done(PipelineLab::kUnwrapInput);
    if (FAILED(ctx.Unwrap(out, &out12))) {
        ctx.Return(in);
        return false;
    }
    lab.Done(PipelineLab::kUnwrapOutput);

    bool ok = false;
    if (ID3D12GraphicsCommandList* list = ctx.BeginCommandList("post-processing")) {
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[0].Transition.pResource   = in12.Get();
        b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[1]                        = b[0];
        b[1].Transition.pResource   = out12.Get();
        b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(2, b);

        bool drawn            = false;
        PostProcessContext pc = {};
        pc.drawn              = &drawn;
        pc.commandList        = list;
        pc.input              = in12.Get();
        pc.output             = out12.Get();
        pc.format             = out12->GetDesc().Format;
        pc.width              = w;
        pc.height             = h;
        pc.frameIndex         = ExtensionManager::Get().GetFrameIndex();
        pc.deltaTimeSeconds   = dt;
        ExtensionManager::Get().DispatchPostProcess(pc, passIndex);

        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        list->ResourceBarrier(2, b);
        lab.Done(PipelineLab::kRecord);
        ctx.Execute(list);
        lab.Done(PipelineLab::kExecute);
        ok = drawn;
    }

    ctx.DeferredRelease(in12.Detach());
    ctx.DeferredRelease(out12.Detach());
    ctx.Return(in);
    ctx.Return(out);
    lab.Done(PipelineLab::kReturn);
    lab.Row(ExtensionManager::Get().GetFrameIndex(), passIndex);
    return ok;
}

// The same pass, put into the stream right after the copy that made its input. False: nothing was issued.
bool FramePipeline::RunSpliced(size_t passIndex, int in, UINT w, UINT h, float dt, bool* drawn)
{
    ExtensionManager& em = ExtensionManager::Get();
    IDirect3DSurface9* const at = m_surfaces[in].Get();
    if (!em.SpliceReady(at)) return false;
    ID3D12Resource* const in12  = splice::Pin(m_targets[in].Get());
    ID3D12Resource* const out12 = splice::Pin(m_targets[1 - in].Get());
    ID3D12GraphicsCommandList* const list = in12 && out12 ? splice::Begin() : nullptr;
    if (!list) return false;

    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = in12;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[1]                        = b[0];
    b[1].Transition.pResource   = out12;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(2, b);

    *drawn                = false;
    PostProcessContext pc = {};
    pc.drawn              = drawn;
    pc.commandList        = list;
    pc.input              = in12;
    pc.output             = out12;
    pc.format             = out12->GetDesc().Format;
    pc.width              = w;
    pc.height             = h;
    pc.frameIndex         = em.GetFrameIndex();
    pc.deltaTimeSeconds   = dt;
    em.DispatchPostProcess(pc, passIndex);

    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    list->ResourceBarrier(2, b);

    SpliceJob job;
    job.resources[0]  = in12;
    job.resources[1]  = out12;
    job.resourceCount = 2;
    job.before        = list;
    if (!em.Splice(at, job)) *drawn = false;
    return true;
}

void FramePipeline::OnPresent(IDirect3DDevice9* device)
{
    if (!m_frequency.QuadPart) {
        QueryPerformanceFrequency(&m_frequency);
        QueryPerformanceCounter(&m_lastTime);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const float dt = static_cast<float>(now.QuadPart - m_lastTime.QuadPart) / static_cast<float>(m_frequency.QuadPart);
    m_lastTime = now;

    ExtensionManager& em = ExtensionManager::Get();
    D3D12Context&     ctx = D3D12Context::Get();

    ComPtr<IDirect3DSurface9> backBuffer;
    device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
    D3DSURFACE_DESC bbDesc = {};
    if (backBuffer) backBuffer->GetDesc(&bbDesc);

    const bool canPostProcess = !m_failed && backBuffer && GetConfig().postProcessing &&
                                em.GetBackend() == Backend::D3D9On12 && ctx.IsReady() && ctx.Device9On12() &&
                                em.AnyWantsPostProcess();

    if (canPostProcess && EnsureTargets(device, bbDesc.Width, bbDesc.Height)) {
        HRESULT hr = device->StretchRect(backBuffer.Get(), nullptr, m_surfaces[0].Get(), nullptr, D3DTEXF_NONE);
        if (SUCCEEDED(hr)) {
            int cur = 0;
            const size_t passes = em.PostProcessPassCount();
            for (size_t i = 0; i < passes; ++i) {
                bool drawn = false;
                if (RunSpliced(i, cur, bbDesc.Width, bbDesc.Height, dt, &drawn)) {
                    if (drawn) cur = 1 - cur;
                    continue;
                }
                if (RunPass(i, m_targets[cur].Get(), m_targets[1 - cur].Get(), bbDesc.Width, bbDesc.Height, dt))
                    cur = 1 - cur;
            }
            if (cur != 0 || passes > 0)
                hr = device->StretchRect(m_surfaces[cur].Get(), nullptr, backBuffer.Get(), nullptr, D3DTEXF_NONE);
        }
        if (FAILED(hr)) {
            BDX_ERROR("Post-process StretchRect failed: %s - post-processing disabled", HResultName(hr));
            m_failed = true;
        }
    }

    if (em.GetFrameIndex() == 0) {
        Startup("first frame presented: the game is running");
        BDX_INFO("First frame presented (%ux%u, backend %s, D3D12 post-process %s)", bbDesc.Width, bbDesc.Height,
                 em.GetBackend() == Backend::D3D9On12 ? "D3D9On12" : em.GetBackend() == Backend::Native ? "Native" : "External",
                 canPostProcess ? "active" : "inactive");
    }

    if (em.GetFrameIndex() == 300) EndRunGuard();

    FrameInfo fi        = {};
    fi.frameIndex       = em.GetFrameIndex();
    fi.deltaTimeSeconds = dt;
    fi.backBuffer       = backBuffer.Get();
    fi.width            = bbDesc.Width;
    fi.height           = bbDesc.Height;
    em.DispatchPresent(fi);

    if (backBuffer && IsScreenshotFrame(fi.frameIndex)) SaveScreenshot(device, backBuffer.Get(), bbDesc, fi.frameIndex);

    em.AdvanceFrame(dt);
    if (ctx.IsReady()) ctx.CollectGarbage();
}

void FramePipeline::WaitForFrame(IDirect3DDevice9* device)
{
    // On Arc, submitting alone can expose partial frames on a visible swap chain.
    // Keep this opt-in. Never block recovery forever on a lost device or bridge.
    static const bool waitForFrame = Presenter::Mode() != 0 || GetConfig().GetInt("Renderer", "WaitBeforePresent", 0) != 0;
    if (waitForFrame && !m_fenceFailed && ExtensionManager::Get().GetBackend() == Backend::D3D9On12) {
        HRESULT hr = S_OK;
        if (!m_presentFence) {
            hr = device->CreateQuery(D3DQUERYTYPE_EVENT, &m_presentFence);
            if (SUCCEEDED(hr)) BDX_INFO("Waiting for frame completion before Present");
        }
        if (SUCCEEDED(hr)) hr = m_presentFence->Issue(D3DISSUE_END);
        if (SUCCEEDED(hr)) {
            const ULONGLONG start = GetTickCount64();
            do {
                hr = m_presentFence->GetData(nullptr, 0, D3DGETDATA_FLUSH);
                if (hr != S_FALSE) break;
                SwitchToThread();
            } while (GetTickCount64() - start < 250);
        }
        if (hr != S_OK) {
            BDX_WARN("Frame completion wait disabled until reset, result 0x%08lx", hr);
            m_fenceFailed = true;
        }
    }
}

}
