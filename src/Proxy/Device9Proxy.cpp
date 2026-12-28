#include "Device9Proxy.h"
#include "PreloadQueue.h"
#include "../Config.h"
#include "Direct3D9Proxy.h"
#include "../D3D12Context.h"
#include "../HeapPool.h"
#include "../MemoryGuard.h"
#include "../DeviceRemoved.h"
#include "../Splice.h"
#include "../ExtensionManager.h"
#include "../FramePipeline.h"
#include "../Presenter.h"
#include "../ShaderOverride.h"
#include "../Display.h"
#include "../Telemetry.h"
#include "../Pace.h"
#include "../StallWatch.h"
#include "../HangTrace.h"
#include "../InlineWorld.h"
#include "../Limiter.h"
#include "../SpikeTrace.h"
#include "../QueueTrace.h"

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace bdx12 {

namespace {
class StateBlock9Proxy final : public IDirect3DStateBlock9 {
public:
    StateBlock9Proxy(IDirect3DStateBlock9* real, Device9Proxy* dev) : m_real(real), m_dev(dev) { m_dev->AddRef(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DStateBlock9)) {
            *ppv = static_cast<IDirect3DStateBlock9*>(this);
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_refs)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG r = InterlockedDecrement(&m_refs);
        if (r == 0) {
            m_real->Release();
            m_dev->Release();
            delete this;
        }
        return static_cast<ULONG>(r);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override
    {
        if (!ppDevice) return D3DERR_INVALIDCALL;
        m_dev->AddRef();
        *ppDevice = m_dev;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Capture() override
    {
        m_dev->RestoreGameState();
        return m_real->Capture();
    }
    HRESULT STDMETHODCALLTYPE Apply() override
    {
        m_dev->RestoreGameState();
        const HRESULT hr = m_real->Apply();
        m_dev->MarkStateDirty();
        return hr;
    }

private:
    IDirect3DStateBlock9* m_real;
    Device9Proxy*         m_dev;
    volatile LONG         m_refs = 1;
};

template <typename T>
T* Weak(T* p)
{
    if (p) p->Release();
    return p;
}

// Drops the registers the device already holds from both ends of an upload.
void TrimKnownConstants(const float* held, const uint32_t* stamps, uint32_t epoch, UINT* start, const float** data, UINT* count)
{
    const auto same = [&](UINT i) {
        const UINT reg = *start + i;
        return stamps[reg] == epoch && memcmp(held + reg * 4, *data + i * 4, 4 * sizeof(float)) == 0;
    };
    while (*count && same(*count - 1)) --*count;
    UINT first = 0;
    while (first < *count && same(first)) ++first;
    *start += first;
    *data  += first * 4;
    *count -= first;
}

bool TestBit(const uint32_t* bits, UINT i) { return (bits[i >> 5] >> (i & 31)) & 1u; }
void SetBit(uint32_t* bits, UINT i) { bits[i >> 5] |= 1u << (i & 31); }
void ClearBit(uint32_t* bits, UINT i) { bits[i >> 5] &= ~(1u << (i & 31)); }

// First set bit at or after i, or count.
UINT NextBit(const uint32_t* bits, UINT i, UINT count)
{
    while (i < count) {
        const uint32_t word = bits[i >> 5] >> (i & 31);
        unsigned long  bit  = 0;
        if (_BitScanForward(&bit, word)) return std::min<UINT>(i + bit, count);
        i = (i | 31) + 1;
    }
    return count;
}

// Sends the dirty registers in as few calls as possible: a short gap of registers whose value is known goes along.
template <typename Dirty, typename Send>
void SendConstants(Dirty& registers, const uint32_t* stamps, uint32_t epoch, Send&& send)
{
    constexpr UINT kMaxGap = 4;
    uint32_t* const dirty = registers.bits;
    const UINT      count = registers.high;
    for (UINT first = NextBit(dirty, registers.low, count); first < count;) {
        UINT last = first;
        for (;;) {
            const UINT next = NextBit(dirty, last + 1, count);
            bool joins = next < count && next - last <= kMaxGap + 1;
            for (UINT i = last + 1; joins && i < next; ++i) joins = stamps[i] == epoch;
            if (!joins) break;
            last = next;
        }
        for (UINT i = first; i <= last; ++i) ClearBit(dirty, i);
        send(first, last - first + 1);
        first = NextBit(dirty, last + 1, count);
    }
    registers.low  = 256;
    registers.high = 0;
}
}

Device9Proxy::Device9Proxy(IDirect3DDevice9* real, Direct3D9Proxy* d3d, const D3DPRESENT_PARAMETERS* pp, HWND focus,
                           UINT adapter, D3DDEVTYPE type)
    : m_real(real), m_d3d(d3d), m_focus(focus), m_adapter(adapter), m_type(type)
{
    m_d3d->AddRef();
    if (pp) m_pp = *pp;

    ExtensionManager& em = ExtensionManager::Get();
    em.SetDevice9(m_real, this);

    IDirect3DDevice9On12* on12 = nullptr;
    if (SUCCEEDED(m_real->QueryInterface(__uuidof(IDirect3DDevice9On12), reinterpret_cast<void**>(&on12))) && on12) {
        ComPtr<ID3D12Device> d12;
        on12->GetD3D12Device(IID_PPV_ARGS(&d12));
        const bool sameDevice = d12 && d12.Get() == D3D12Context::Get().Device();
        D3D12Context::Get().SetDevice9On12(sameDevice ? on12 : nullptr);
        on12->Release();
        if (sameDevice)
            BDX_INFO("D3D9 device is running on D3D9On12 (shared ID3D12Device/queue confirmed)");
        else
            BDX_WARN("D3D9On12 device does not use the BullyDX12 D3D12 device - D3D12 interop disabled");
    } else if (em.GetBackend() == Backend::D3D9On12) {
        BDX_WARN("Device does not expose IDirect3DDevice9On12 - running without D3D12 interop");
    }

    ResetShadow();
    em.DispatchDeviceCreated(MakeDeviceInfo());
}

Device9Proxy::~Device9Proxy() { m_d3d->Release(); }

void Device9Proxy::OnDeviceGoingAway()
{
    RestoreGameState();
    splice::Settle();
    ExtensionManager::Get().DispatchDeviceLost();
    splice::DeviceLost();
    FramePipeline::Get().ReleaseDeviceObjects();
    Presenter::Get().ReleaseDeviceObjects();
    if (D3D12Context::Get().IsReady()) {
        D3D12Context::Get().WaitIdle();
        D3D12Context::Get().CollectGarbage();
    }
}

HRESULT Device9Proxy::QueryInterface(REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DDevice9)) {
        *ppv = static_cast<IDirect3DDevice9*>(this);
        AddRef();
        return S_OK;
    }
    return m_real->QueryInterface(riid, ppv);
}

ULONG Device9Proxy::AddRef() { return static_cast<ULONG>(InterlockedIncrement(&m_refs)); }

ULONG Device9Proxy::Release()
{
    const LONG r = InterlockedDecrement(&m_refs);
    if (r == 0) {
        BDX_INFO("Device released by the game - shutting down device objects");
        OnDeviceGoingAway();
        Presenter::Get().Shutdown();
        BDX_TRACE("Device objects released, GPU idle");
        D3D12Context::Get().SetDevice9On12(nullptr);
        ExtensionManager::Get().SetDevice9(nullptr, nullptr);
        ShaderRegistry::Get().Clear();
        ReleaseShaderHolds();
        const ULONG left = m_real->Release();
        BDX_INFO("Backend device released (remaining references: %lu)", left);
        delete this;
    }
    return static_cast<ULONG>(r);
}

DeviceInfo Device9Proxy::MakeDeviceInfo() const
{
    DeviceInfo i    = {};
    i.device9       = m_real;
    i.presentParams = m_pp;
    i.focusWindow   = m_focus;
    i.adapter       = m_adapter;
    i.deviceType    = m_type;
    return i;
}

void Device9Proxy::ResetShadow()
{
    m_s = Shadow{};
    const D3DMATRIX identity = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
    m_s.world = m_s.view = m_s.proj = identity;
    m_stateDirty = true;
    ReleaseShaderHolds();
    DropPendingState();
    ForgetDeviceState();
}

void Device9Proxy::ReleaseShaderHolds()
{
    m_vsPending = m_psPending = false;
    m_vsSet = m_psSet = false;
    m_vsHold.Reset();
    m_psHold.Reset();
}

void Device9Proxy::ForgetDeviceState()
{
    ++m_epoch;
    ++m_objectEpoch;
    m_boundVsKnown = m_boundPsKnown = false;
}

uint32_t Device9Proxy::ObjectEpoch()
{
    const uint32_t created = m_created.load(std::memory_order_acquire);
    if (created != m_createdSeen) {
        m_createdSeen = created;
        ++m_objectEpoch;
        m_boundVsKnown = m_boundPsKnown = false;
    }
    return m_objectEpoch;
}

uint64_t Device9Proxy::HashOf(IUnknown* shader)
{
    if (!shader) return 0;
    const ShaderRegistry& registry = ShaderRegistry::Get();
    const uint32_t version = registry.Version();
    if (version != m_hashVersion) {
        for (HashEntry& e : m_hashes) e = HashEntry{};
        m_hashVersion = version;
    }
    const uintptr_t a = reinterpret_cast<uintptr_t>(shader);
    HashEntry& e = m_hashes[((a >> 4) ^ (a >> 12)) & 255];
    if (e.shader != shader) e = {shader, registry.HashOf(shader)};
    return e.hash;
}

HRESULT Device9Proxy::BindVertexShader(IDirect3DVertexShader9* shader)
{
    ObjectEpoch();
    if (Same(kCallShader, m_boundVsKnown && m_boundVs == shader)) return D3D_OK;
    const HRESULT hr = m_real->SetVertexShader(shader);
    m_boundVs      = shader;
    m_boundVsKnown = SUCCEEDED(hr);
    return hr;
}

HRESULT Device9Proxy::BindPixelShader(IDirect3DPixelShader9* shader)
{
    ObjectEpoch();
    if (Same(kCallShader, m_boundPsKnown && m_boundPs == shader)) return D3D_OK;
    const HRESULT hr = m_real->SetPixelShader(shader);
    m_boundPs      = shader;
    m_boundPsKnown = SUCCEEDED(hr);
    return hr;
}

void Device9Proxy::BindGameShaders()
{
    if (m_vsPending) { BindVertexShader(m_s.vs); m_vsPending = false; }
    if (m_psPending) { BindPixelShader(m_s.ps); m_psPending = false; }
}

HRESULT Device9Proxy::BindExtraTargets(IDirect3DSurface9* const targets[3])
{
    for (DWORD i = 0; i < 3; ++i) {
        if (m_extra[i] == targets[i]) continue;
        const HRESULT hr = m_real->SetRenderTarget(i + 1, targets[i]);
        if (FAILED(hr)) return hr;
        m_extra[i] = targets[i];
    }
    return D3D_OK;
}

void Device9Proxy::ReleaseExtraTargets()
{
    for (DWORD i = 0; i < 3; ++i) {
        if (!m_extra[i]) continue;
        m_real->SetRenderTarget(i + 1, nullptr);
        m_extra[i] = nullptr;
    }
}

HRESULT Device9Proxy::SetOverlay(UINT start, const float* data, UINT count)
{
    const size_t bytes = count * 4 * sizeof(float);
    if (m_overlayCount && (m_overlayStart != start || m_overlayCount != count)) RemoveOverlay();
    if (!count) return D3D_OK;
    if (count > kMaxOverlay || start + count > 224 || !data) return D3DERR_INVALIDCALL;
    if (Same(kCallConstants, m_overlayCount && memcmp(m_overlay, data, bytes) == 0)) return D3D_OK;
    const HRESULT hr = m_real->SetPixelShaderConstantF(start, data, count);
    if (FAILED(hr)) return hr;
    memcpy(m_overlay, data, bytes);
    m_overlayStart = start;
    m_overlayCount = count;
    return hr;
}

void Device9Proxy::RemoveOverlay()
{
    m_psDirty.Mark(m_overlayStart, m_overlayCount);
    m_overlayCount = 0;
}

void Device9Proxy::NoteSendFailure(const char* what, HRESULT hr)
{
    if (m_sendFailures++ < 8) BDX_WARN("The device refused a %s set by the game: %s", what, HResultName(hr));
}

HRESULT Device9Proxy::SendRenderState(UINT state, DWORD value)
{
    const HRESULT hr = m_real->SetRenderState(static_cast<D3DRENDERSTATETYPE>(state), value);
    ++m_count.sent[kCallRender];
    m_known.renderValue[state] = value;
    m_known.renderState[state] = SUCCEEDED(hr) ? m_epoch : 0;
    return hr;
}

void Device9Proxy::FlushRenderStates()
{
    for (UINT word = 0; word < 8; ++word) {
        uint32_t      bits = m_renderDirty[word];
        unsigned long bit  = 0;
        m_renderDirty[word] = 0;
        while (_BitScanForward(&bit, bits)) {
            bits &= bits - 1;
            const UINT    i  = word * 32 + bit;
            const HRESULT hr = SendRenderState(i, m_s.renderStates[i]);
            if (FAILED(hr)) NoteSendFailure("render state", hr);
        }
    }
}

// The overridden states stay marked where they differ from the game's, so that the next draw puts them back unless it
// overrides them too.
HRESULT Device9Proxy::ApplyOverrides(const RenderStateOverride* states, UINT count)
{
    HRESULT result = D3D_OK;
    for (UINT n = 0; n < count; ++n) {
        const UINT i = static_cast<UINT>(states[n].state);
        if (i >= 256) return D3DERR_INVALIDCALL;
        ClearBit(m_renderDirty, i);
        if (m_known.renderState[i] == m_epoch && m_known.renderValue[i] == states[n].value) continue;
        const HRESULT hr = SendRenderState(i, states[n].value);
        if (FAILED(hr)) result = hr;
    }
    FlushRenderStates();
    for (UINT n = 0; n < count; ++n) {
        const UINT i = static_cast<UINT>(states[n].state);
        if (m_known.renderState[i] != m_epoch || m_known.renderValue[i] != m_s.renderStates[i]) SetBit(m_renderDirty, i);
    }
    return result;
}

void Device9Proxy::FlushSamplers()
{
    unsigned long s = 0;
    while (_BitScanForward(&s, m_samplersDirty)) {
        m_samplersDirty &= m_samplersDirty - 1;
        uint32_t      bits = m_samplerDirty[s];
        unsigned long i    = 0;
        m_samplerDirty[s] = 0;
        while (_BitScanForward(&i, bits)) {
            bits &= bits - 1;
            const HRESULT hr = m_real->SetSamplerState(s, static_cast<D3DSAMPLERSTATETYPE>(i), m_sampler[s][i]);
            ++m_count.sent[kCallSampler];
            m_known.sampler[s][i]      = m_sampler[s][i];
            m_known.samplerStamp[s][i] = SUCCEEDED(hr) ? m_epoch : 0;
            if (FAILED(hr)) NoteSendFailure("sampler state", hr);
        }
    }
}

void Device9Proxy::FlushVertexConstants()
{
    SendConstants(m_vsDirty, m_known.vsConst, m_epoch, [&](UINT start, UINT count) {
        const HRESULT hr = m_real->SetVertexShaderConstantF(start, &m_s.vsConst[start * 4], count);
        ++m_count.sent[kCallConstants];
        if (SUCCEEDED(hr)) return;
        for (UINT i = 0; i < count; ++i) m_known.vsConst[start + i] = 0;
        NoteSendFailure("vertex shader constant", hr);
    });
}

// The registers under an overlay belong to the replaced draw; removing the overlay marks them.
void Device9Proxy::FlushPixelConstants()
{
    const auto send = [&](UINT start, UINT count) {
        const HRESULT hr = m_real->SetPixelShaderConstantF(start, &m_s.psConst[start * 4], count);
        ++m_count.sent[kCallConstants];
        if (SUCCEEDED(hr)) return;
        for (UINT i = 0; i < count; ++i) m_known.psConst[start + i] = 0;
        NoteSendFailure("pixel shader constant", hr);
    };
    if (!m_overlayCount) return SendConstants(m_psDirty, m_known.psConst, m_epoch, send);
    uint32_t held[kMaxOverlay];
    for (UINT i = 0; i < m_overlayCount; ++i) {
        const UINT reg = m_overlayStart + i;
        held[i] = m_known.psConst[reg];
        m_known.psConst[reg] = 0;  // no run may cross it
        ClearBit(m_psDirty.bits, reg);
    }
    SendConstants(m_psDirty, m_known.psConst, m_epoch, send);
    for (UINT i = 0; i < m_overlayCount; ++i) m_known.psConst[m_overlayStart + i] = held[i];
}

void Device9Proxy::FlushState()
{
    FlushRenderStates();
    FlushSamplers();
    FlushVertexConstants();
    FlushPixelConstants();
}

void Device9Proxy::DropPendingState()
{
    memset(m_renderDirty, 0, sizeof(m_renderDirty));
    memset(m_samplerDirty, 0, sizeof(m_samplerDirty));
    m_vsDirty = DirtyRegisters{};
    m_psDirty = DirtyRegisters{};
    m_samplersDirty = 0;
    m_overlayCount  = 0;
}

void Device9Proxy::RestoreGameState()
{
    ReleaseExtraTargets();
    RemoveOverlay();
    BindGameShaders();
    FlushState();
}

HRESULT Device9Proxy::IssueDraw(const DrawCallInfo& d, const DrawReplacement* r)
{
    if (r) {
        HRESULT hr = D3D_OK;
        if (r->vertexShader) {
            m_vsPending = true;
            hr = BindVertexShader(r->vertexShader);
        } else if (m_vsPending) {
            hr = BindVertexShader(m_s.vs);
            m_vsPending = false;
        }
        if (FAILED(hr)) return hr;
        if (r->pixelShader) {
            m_psPending = true;
            hr = BindPixelShader(r->pixelShader);
        } else if (m_psPending) {
            hr = BindPixelShader(m_s.ps);
            m_psPending = false;
        }
        if (FAILED(hr)) return hr;
        if (FAILED(hr = SetOverlay(r->psConstantStart, r->psConstants, r->psConstantCount))) return hr;
        if (FAILED(hr = BindExtraTargets(r->extraTargets))) return hr;
        if (FAILED(hr = ApplyOverrides(r->renderStates, r->renderStateCount))) return hr;
        FlushSamplers();
        FlushVertexConstants();
        FlushPixelConstants();
        ++m_count.replaced;
    } else {
        RestoreGameState();
    }
    switch (d.kind) {
    case DrawKind::IndexedPrimitive:
        return m_real->DrawIndexedPrimitive(d.primitiveType, d.baseVertexIndex, d.minVertexIndex, d.numVertices,
                                            d.startIndexOrVertex, d.primitiveCount);
    case DrawKind::Primitive:
        return m_real->DrawPrimitive(d.primitiveType, d.startIndexOrVertex, d.primitiveCount);
    default:
        return D3DERR_INVALIDCALL;  // the vertices of UP draws are not in DrawCallInfo
    }
}

void Device9Proxy::ReportCounters()
{
    if (++m_count.frames < 600) return;
    static const char* const kNames[8] = {"render", "sampler", "stage", "texture", "geometry", "transform", "constants", "shader"};
    const double n = static_cast<double>(m_count.frames);
    char line[512];
    int  used = 0;
    for (int i = 0; i < 8; ++i)
        used += sprintf_s(line + used, sizeof(line) - used, " %s %.0f/%.0f", kNames[i], m_count.sent[i] / n, m_count.same[i] / n);
    BDX_INFO("State calls per frame, sent/already set:%s | game draws %.0f, issued with replaced shaders %.0f | objects created on other threads so far %u", line,
             m_count.draws / n, m_count.replaced / n, m_createdElsewhere.load());
    m_count = Counters{};
}

void Device9Proxy::RefreshDeclaration()
{
    m_declDirty = false;
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (SUCCEEDED(m_real->GetVertexDeclaration(&decl))) m_s.decl = Weak(decl);
}

// A pure device may refuse some of these. What is already known is left alone, so a refusal cannot spoil it.
void Device9Proxy::RefreshShadowFromDevice()
{
    RestoreGameState();
    m_stateDirty = false;

    ComPtr<IDirect3DVertexShader9> vs;
    if (SUCCEEDED(m_real->GetVertexShader(&vs))) { m_s.vs = vs.Get(); m_vsHold = vs; m_vsSet = true; }
    ComPtr<IDirect3DPixelShader9> ps;
    if (SUCCEEDED(m_real->GetPixelShader(&ps))) { m_s.ps = ps.Get(); m_psHold = ps; m_psSet = true; }
    m_s.vsHash = HashOf(m_s.vs);
    m_s.psHash = HashOf(m_s.ps);

    for (UINT i = 0; i < 4; ++i) {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT off = 0, stride = 0;
        if (SUCCEEDED(m_real->GetStreamSource(i, &vb, &off, &stride))) {
            m_s.stream[i] = Weak(vb);
            m_s.offset[i] = off;
            m_s.stride[i] = stride;
        }
    }
    IDirect3DIndexBuffer9* ib = nullptr;
    if (SUCCEEDED(m_real->GetIndices(&ib))) m_s.indices = Weak(ib);
    RefreshDeclaration();
    if (m_known.fvf != m_epoch) m_real->GetFVF(&m_s.fvf);
    for (DWORD i = 0; i < 8; ++i) {
        IDirect3DBaseTexture9* t = nullptr;
        if (SUCCEEDED(m_real->GetTexture(i, &t))) m_s.textures[i] = Weak(t);
    }
    IDirect3DSurface9* rt = nullptr;
    m_s.rt0 = SUCCEEDED(m_real->GetRenderTarget(0, &rt)) ? Weak(rt) : nullptr;
    IDirect3DSurface9* ds = nullptr;
    m_s.ds = SUCCEEDED(m_real->GetDepthStencilSurface(&ds)) ? Weak(ds) : nullptr;

    std::vector<float> registers(256 * 4);
    if (SUCCEEDED(m_real->GetVertexShaderConstantF(0, registers.data(), 256))) memcpy(m_s.vsConst, registers.data(), sizeof(m_s.vsConst));
    if (SUCCEEDED(m_real->GetPixelShaderConstantF(0, registers.data(), 224))) memcpy(m_s.psConst, registers.data(), sizeof(m_s.psConst));
    if (m_known.transform[0] != m_epoch) m_real->GetTransform(D3DTS_WORLD, &m_s.world);
    if (m_known.transform[1] != m_epoch) m_real->GetTransform(D3DTS_VIEW, &m_s.view);
    if (m_known.transform[2] != m_epoch) m_real->GetTransform(D3DTS_PROJECTION, &m_s.proj);
    for (DWORD i = 0; i < 256; ++i)
        if (m_known.renderState[i] != m_epoch && SUCCEEDED(m_real->GetRenderState(static_cast<D3DRENDERSTATETYPE>(i), &m_s.renderStates[i]))) {
            m_known.renderValue[i] = m_s.renderStates[i];
            m_known.renderState[i] = m_epoch;
        }
    if (m_known.viewport != m_epoch) m_real->GetViewport(&m_s.viewport);
}

DrawResult Device9Proxy::NotifyDraw(DrawKind kind, D3DPRIMITIVETYPE type, INT baseVertex, UINT minVertex,
                                    UINT numVertices, UINT start, UINT primCount)
{
    telemetry::Scope telemetryScope(telemetry::kDrawHook);
    if (removed::Holding()) return DrawResult::Skip;
    ExtensionManager& em = ExtensionManager::Get();
    if (!em.HasExtensions()) return DrawResult::Continue;
    if (m_stateDirty) RefreshShadowFromDevice();
    else if (m_declDirty) RefreshDeclaration();

    DrawCallInfo d        = {};
    d.kind                = kind;
    d.primitiveType       = type;
    d.baseVertexIndex     = baseVertex;
    d.minVertexIndex      = minVertex;
    d.numVertices         = numVertices;
    d.startIndexOrVertex  = start;
    d.primitiveCount      = primCount;
    for (int i = 0; i < 4; ++i) {
        d.streamSource[i] = m_s.stream[i];
        d.streamOffset[i] = m_s.offset[i];
        d.streamStride[i] = m_s.stride[i];
    }
    d.indexBuffer         = m_s.indices;
    d.vertexDeclaration   = m_s.decl;
    d.fvf                 = m_s.fvf;
    d.vertexShader        = m_s.vs;
    d.pixelShader         = m_s.ps;
    d.vertexShaderHash    = m_s.vsHash;
    d.pixelShaderHash     = m_s.psHash;
    d.vsConstantsF        = m_s.vsConst;
    d.psConstantsF        = m_s.psConst;
    d.worldTransform      = &m_s.world;
    d.viewTransform       = &m_s.view;
    d.projectionTransform = &m_s.proj;
    d.renderTarget0       = m_s.rt0;
    d.depthStencil        = m_s.ds;
    for (int i = 0; i < 8; ++i) d.textures[i] = m_s.textures[i];
    d.frameIndex          = em.GetFrameIndex();
    d.renderStates        = m_s.renderStates;
    d.viewport            = m_s.viewport;
    return em.DispatchDraw(d);
}

HRESULT Device9Proxy::GetDirect3D(IDirect3D9** pp)
{
    if (!pp) return D3DERR_INVALIDCALL;
    m_d3d->AddRef();
    *pp = m_d3d;
    return D3D_OK;
}

HRESULT Device9Proxy::Reset(D3DPRESENT_PARAMETERS* pp)
{
    BDX_INFO("Reset(%ux%u, windowed %d)", pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0,
             pp ? pp->Windowed : 0);
    if (removed::Holding()) return D3DERR_DEVICELOST;
    OnDeviceGoingAway();
    if (!pp) return D3DERR_INVALIDCALL;
    D3DPRESENT_PARAMETERS realPp;
    Display::Get().MakeRealParameters(*pp, m_focus, &realPp);
    const HRESULT hr = m_real->Reset(&realPp);
    if (SUCCEEDED(hr)) Display::Get().ApplyWindow();
    ResetShadow();
    if (SUCCEEDED(hr)) {
        m_pp = realPp;
        ExtensionManager::Get().DispatchDeviceReset(MakeDeviceInfo());
    } else {
        BDX_WARN("Reset failed: %s", HResultName(hr));
        removed::Failed("Reset", hr);
    }
    return hr;
}

HRESULT Device9Proxy::Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty)
{
    if (removed::Holding()) return D3DERR_DEVICELOST;
    LARGE_INTEGER t0, t1, t2, t3;
    QueryPerformanceCounter(&t0);
    RestoreGameState();
    heappool::Frame(ExtensionManager::Get().GetFrameIndex());
    memoryguard::Frame(ExtensionManager::Get().GetFrameIndex());
    m_use.Frame();
    FramePipeline::Get().OnPresent(m_real);
    Display::Get().Maintain();
    // A late RT failure cannot recreate shadows in a world already drawn.
    // Keep the last valid image for this interval. Still report device loss.
    const bool hold = ExtensionManager::Get().ConsumeFrameHold();
    if (hold) BDX_INFO("Present held for incomplete frame");
    Presenter& presenter = Presenter::Get();
    const bool own = Presenter::Mode() != 0 && m_pp.Windowed && (Display::Get().Borderless() || (!src && !dst && !wnd && !dirty));
    if (!own) FramePipeline::Get().WaitForFrame(m_real);
    QueryPerformanceCounter(&t1);
    t2 = t1;
    HRESULT hr = S_OK;
    if (hold) {
        // Our own last image stays too.
        if (own) presenter.Kick(m_real);
        hr = m_real->TestCooperativeLevel();
    } else {
        bool shown = false;
        if (own) {
            hr    = m_real->TestCooperativeLevel();
            shown = SUCCEEDED(hr) && presenter.Show(m_real, m_pp.hDeviceWindow ? m_pp.hDeviceWindow : m_focus);
            if (!shown) FramePipeline::Get().WaitForFrame(m_real);
        }
        if (!shown) {
            hr = Display::Get().Borderless() ? m_real->Present(nullptr, nullptr, nullptr, nullptr) : m_real->Present(src, dst, wnd, dirty);
            if (SUCCEEDED(hr)) presenter.StepAside();
        }
    }
    if (FAILED(hr)) removed::Failed("Present", hr);
    if (gputrace::On()) {  // the frame was counted in OnPresent
        gputrace::Frame(ExtensionManager::Get().GetFrameIndex() - 1, D3D12Context::Get().SignaledValue(), D3D12Context::Get().CompletedValue());
    }
    QueryPerformanceCounter(&t3);
    telemetry::OnPresent(t0, t1, t2, t3, hr);
    m_renderThread = GetCurrentThreadId();
    ForgetDeviceState();  // the menu and the post-processing use the device directly
    ReportCounters();

    static unsigned s_presents = 0;
    static HRESULT  s_lastHr   = S_OK;
    ++s_presents;
    if (s_presents <= 3 || hr != s_lastHr) {
        HWND w = m_pp.hDeviceWindow ? m_pp.hDeviceWindow : m_focus;
        RECT wr = {}, cr = {};
        if (w) { GetWindowRect(w, &wr); GetClientRect(w, &cr); }
        BDX_INFO("Present #%u -> %s | window %p %s%s%s rect %ld,%ld %ldx%ld client %ldx%ld | back buffer %ux%u fmt %d swap %d x%u",
                 s_presents, HResultName(hr), w, w && IsWindowVisible(w) ? "visible" : "HIDDEN", w && IsIconic(w) ? " iconic" : "",
                 w && GetForegroundWindow() == w ? " foreground" : " background", wr.left, wr.top, wr.right - wr.left,
                 wr.bottom - wr.top, cr.right - cr.left, cr.bottom - cr.top, m_pp.BackBufferWidth, m_pp.BackBufferHeight,
                 static_cast<int>(m_pp.BackBufferFormat), static_cast<int>(m_pp.SwapEffect), m_pp.BackBufferCount);
        s_lastHr = hr;
    }
    return hr;
}

HRESULT Device9Proxy::BeginScene()
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    const HRESULT hr = m_real->BeginScene();
    if (SUCCEEDED(hr)) ExtensionManager::Get().DispatchBeginScene();
    return hr;
}

HRESULT Device9Proxy::EndScene()
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ReleaseExtraTargets();
    FlushState();
    ExtensionManager::Get().DispatchEndScene();
    return m_real->EndScene();
}

HRESULT Device9Proxy::SetTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX* m)
{
    const int slot = state == D3DTS_WORLD ? 0 : state == D3DTS_VIEW ? 1 : state == D3DTS_PROJECTION ? 2 : -1;
    if (slot < 0 || !m || m_inStateBlockRecord) return m_real->SetTransform(state, m);
    D3DMATRIX& held = slot == 0 ? m_s.world : slot == 1 ? m_s.view : m_s.proj;
    if (Same(kCallTransform, m_known.transform[slot] == m_epoch && memcmp(&held, m, sizeof(held)) == 0)) return D3D_OK;
    const HRESULT hr = m_real->SetTransform(state, m);
    if (SUCCEEDED(hr)) held = *m;
    m_known.transform[slot] = SUCCEEDED(hr) ? m_epoch : 0;
    return hr;
}

HRESULT Device9Proxy::MultiplyTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX* m)
{
    const HRESULT hr = m_real->MultiplyTransform(state, m);
    if (SUCCEEDED(hr) && !m_inStateBlockRecord) {
        m_stateDirty = true;
        for (uint32_t& stamp : m_known.transform) stamp = 0;
    }
    return hr;
}

HRESULT Device9Proxy::SetLight(DWORD index, const D3DLIGHT9* light)
{
    const HRESULT hr = m_real->SetLight(index, light);
    if (SUCCEEDED(hr) && light && !m_inStateBlockRecord) ExtensionManager::Get().DispatchSetLight(index, *light);
    return hr;
}

HRESULT Device9Proxy::LightEnable(DWORD index, BOOL enable)
{
    const HRESULT hr = m_real->LightEnable(index, enable);
    if (SUCCEEDED(hr) && !m_inStateBlockRecord) ExtensionManager::Get().DispatchLightEnable(index, enable);
    return hr;
}

HRESULT Device9Proxy::CreateStateBlock(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** ppSB)
{
    if (!ppSB) return D3DERR_INVALIDCALL;
    IDirect3DStateBlock9* sb = nullptr;
    RestoreGameState();
    const HRESULT hr = m_real->CreateStateBlock(type, &sb);
    *ppSB = SUCCEEDED(hr) && sb ? new StateBlock9Proxy(sb, this) : nullptr;
    return hr;
}

HRESULT Device9Proxy::BeginStateBlock()
{
    RestoreGameState();
    const HRESULT hr = m_real->BeginStateBlock();
    if (SUCCEEDED(hr)) m_inStateBlockRecord = true;
    return hr;
}

HRESULT Device9Proxy::EndStateBlock(IDirect3DStateBlock9** ppSB)
{
    if (!ppSB) return D3DERR_INVALIDCALL;
    IDirect3DStateBlock9* sb = nullptr;
    const HRESULT hr = m_real->EndStateBlock(&sb);
    m_inStateBlockRecord = false;
    *ppSB = SUCCEEDED(hr) && sb ? new StateBlock9Proxy(sb, this) : nullptr;
    return hr;
}

HRESULT Device9Proxy::SetTexture(DWORD stage, IDirect3DBaseTexture9* tex)
{
    if (stage >= 16 || m_inStateBlockRecord) return m_real->SetTexture(stage, tex);
    const uint32_t epoch = ObjectEpoch();
    if (Same(kCallTexture, m_known.textureStamp[stage] == epoch && m_known.texture[stage] == tex)) return D3D_OK;
    const HRESULT hr = m_real->SetTexture(stage, tex);
    if (SUCCEEDED(hr) && stage < 8) m_s.textures[stage] = tex;
    m_known.texture[stage]      = tex;
    m_known.textureStamp[stage] = SUCCEEDED(hr) ? epoch : 0;
    return hr;
}

HRESULT Device9Proxy::SetRenderTarget(DWORD index, IDirect3DSurface9* rt)
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ReleaseExtraTargets();
    const HRESULT hr = m_real->SetRenderTarget(index, rt);
    if (index == 0) m_known.viewport = 0;
    if (SUCCEEDED(hr) && index == 0) {
        m_s.rt0 = rt;
        m_real->GetViewport(&m_s.viewport);
    }
    return hr;
}

HRESULT Device9Proxy::SetDepthStencilSurface(IDirect3DSurface9* ds)
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ReleaseExtraTargets();
    const HRESULT hr = m_real->SetDepthStencilSurface(ds);
    if (SUCCEEDED(hr)) m_s.ds = ds;
    return hr;
}

HRESULT Device9Proxy::SetVertexDeclaration(IDirect3DVertexDeclaration9* decl)
{
    if (m_inStateBlockRecord) return m_real->SetVertexDeclaration(decl);
    const uint32_t epoch = ObjectEpoch();
    if (Same(kCallGeometry, m_known.decl == epoch && m_s.decl == decl)) return D3D_OK;
    const HRESULT hr = m_real->SetVertexDeclaration(decl);
    if (SUCCEEDED(hr)) {
        m_s.decl = decl;
        m_s.fvf  = 0;
    }
    m_known.decl = SUCCEEDED(hr) ? epoch : 0;
    m_known.fvf  = 0;
    return hr;
}

HRESULT Device9Proxy::SetFVF(DWORD fvf)
{
    if (m_inStateBlockRecord) return m_real->SetFVF(fvf);
    if (Same(kCallGeometry, fvf && m_known.fvf == m_epoch && m_s.fvf == fvf)) return D3D_OK;
    const HRESULT hr = m_real->SetFVF(fvf);
    if (SUCCEEDED(hr)) {
        m_s.fvf = fvf;
        if (fvf) m_declDirty = true;  // the runtime picks the declaration
    }
    m_known.decl = 0;
    m_known.fvf  = SUCCEEDED(hr) ? m_epoch : 0;
    return hr;
}

HRESULT Device9Proxy::SetStreamSource(UINT n, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride)
{
    if (n >= 4 && vb) m_hiddenStreams = true;
    if (n >= 4 || m_inStateBlockRecord) return m_real->SetStreamSource(n, vb, offset, stride);
    const uint32_t epoch = ObjectEpoch();
    if (Same(kCallGeometry, m_known.stream[n] == epoch && m_s.stream[n] == vb && m_s.offset[n] == offset && m_s.stride[n] == stride))
        return D3D_OK;
    const HRESULT hr = m_real->SetStreamSource(n, vb, offset, stride);
    if (SUCCEEDED(hr)) {
        m_s.stream[n] = vb;
        m_s.offset[n] = offset;
        m_s.stride[n] = stride;
    }
    m_known.stream[n] = SUCCEEDED(hr) ? epoch : 0;
    return hr;
}

HRESULT Device9Proxy::SetIndices(IDirect3DIndexBuffer9* ib)
{
    if (m_inStateBlockRecord) return m_real->SetIndices(ib);
    const uint32_t epoch = ObjectEpoch();
    if (Same(kCallGeometry, m_known.indices == epoch && m_s.indices == ib)) return D3D_OK;
    const HRESULT hr = m_real->SetIndices(ib);
    if (SUCCEEDED(hr)) m_s.indices = ib;
    m_known.indices = SUCCEEDED(hr) ? epoch : 0;
    return hr;
}

HRESULT Device9Proxy::CreateVertexShader(const DWORD* fn, IDirect3DVertexShader9** pp)
{
    telemetry::Scope telemetryScope(telemetry::kCreate);
    uint64_t hash = 0;
    const DWORD* code = ShaderRegistry::Get().Resolve(ShaderStage::Vertex, fn, &hash);
    HRESULT hr = m_real->CreateVertexShader(code, pp);
    if (FAILED(hr) && code != fn) {
        BDX_ERROR("Replacement vertex shader %016llx rejected (%s) - using the original", hash, HResultName(hr));
        hr   = m_real->CreateVertexShader(fn, pp);
        code = fn;
    }
    if (SUCCEEDED(hr) && pp && *pp) {
        ShaderRegistry::Get().Register(*pp, hash);
        ShaderRegistry::Get().RegisterConstants(ShaderStage::Vertex, hash, code);
        Created(hr, pp);
    }
    return hr;
}

HRESULT Device9Proxy::CreatePixelShader(const DWORD* fn, IDirect3DPixelShader9** pp)
{
    telemetry::Scope telemetryScope(telemetry::kCreate);
    uint64_t hash = 0;
    const DWORD* code = ShaderRegistry::Get().Resolve(ShaderStage::Pixel, fn, &hash);
    HRESULT hr = m_real->CreatePixelShader(code, pp);
    if (FAILED(hr) && code != fn) {
        BDX_ERROR("Replacement pixel shader %016llx rejected (%s) - using the original", hash, HResultName(hr));
        hr   = m_real->CreatePixelShader(fn, pp);
        code = fn;
    }
    if (SUCCEEDED(hr) && pp && *pp) {
        ShaderRegistry::Get().Register(*pp, hash);
        ShaderRegistry::Get().RegisterConstants(ShaderStage::Pixel, hash, code);
        Created(hr, pp);
    }
    return hr;
}

HRESULT Device9Proxy::SetVertexShader(IDirect3DVertexShader9* s)
{
    if (m_inStateBlockRecord) return m_real->SetVertexShader(s);
    if (m_vsSet && m_s.vs == s) return D3D_OK;
    m_vsHold    = s;
    m_s.vs      = s;
    m_s.vsHash  = HashOf(s);
    m_vsSet     = true;
    m_vsPending = true;
    return D3D_OK;
}

HRESULT Device9Proxy::SetPixelShader(IDirect3DPixelShader9* s)
{
    if (m_inStateBlockRecord) return m_real->SetPixelShader(s);
    if (m_psSet && m_s.ps == s) return D3D_OK;
    m_psHold    = s;
    m_s.ps      = s;
    m_s.psHash  = HashOf(s);
    m_psSet     = true;
    m_psPending = true;
    return D3D_OK;
}

HRESULT Device9Proxy::SetVertexShaderConstantF(UINT start, const float* data, UINT count)
{
    if (!data || !count || m_inStateBlockRecord || start >= 256 || count > 256 - start)
        return m_real->SetVertexShaderConstantF(start, data, count);
    TrimKnownConstants(m_s.vsConst, m_known.vsConst, m_epoch, &start, &data, &count);
    if (!count) { ++m_count.same[kCallConstants]; return D3D_OK; }
    memcpy(&m_s.vsConst[start * 4], data, count * 4 * sizeof(float));
    for (UINT i = start; i < start + count; ++i) m_known.vsConst[i] = m_epoch;
    m_vsDirty.Mark(start, count);
    return D3D_OK;
}

HRESULT Device9Proxy::SetPixelShaderConstantF(UINT start, const float* data, UINT count)
{
    if (!data || !count || m_inStateBlockRecord || start >= 224 || count > 224 - start)
        return m_real->SetPixelShaderConstantF(start, data, count);
    TrimKnownConstants(m_s.psConst, m_known.psConst, m_epoch, &start, &data, &count);
    if (!count) { ++m_count.same[kCallConstants]; return D3D_OK; }
    memcpy(&m_s.psConst[start * 4], data, count * 4 * sizeof(float));
    for (UINT i = start; i < start + count; ++i) m_known.psConst[i] = m_epoch;
    m_psDirty.Mark(start, count);
    return D3D_OK;
}

static UINT VertexCount(D3DPRIMITIVETYPE t, UINT primitives)
{
    switch (t) {
    case D3DPT_POINTLIST: return primitives;
    case D3DPT_LINELIST:  return primitives * 2;
    case D3DPT_LINESTRIP: return primitives + 1;
    case D3DPT_TRIANGLELIST: return primitives * 3;
    default: return primitives + 2;
    }
}

// Behind NotifyDraw, which has brought m_s up to date. A draw that an extension replaced used the same buffers.
void Device9Proxy::NoteUse(int64_t firstVertex, UINT vertices, bool indexed)
{
    if (m_hiddenStreams) return m_use.DrawnBlind();
    if (m_stateDirty) RefreshShadowFromDevice();  // without extensions nobody has
    for (UINT n = 0; n < 4; ++n) {
        if (!m_s.stream[n]) continue;
        const int64_t begin = m_s.offset[n] + firstVertex * m_s.stride[n], end = begin + static_cast<int64_t>(vertices) * m_s.stride[n];
        if (begin >= 0 && begin < end && end <= UINT32_MAX) m_use.Drawn(m_s.stream[n], static_cast<uint32_t>(begin), static_cast<uint32_t>(end));
        else m_use.Drawn(m_s.stream[n], 0, UINT32_MAX);
    }
    if (indexed && m_s.indices) m_use.Drawn(m_s.indices, 0, UINT32_MAX);
}

HRESULT Device9Proxy::DrawPrimitive(D3DPRIMITIVETYPE t, UINT startVertex, UINT primCount)
{
    telemetry::Scope telemetryScope(telemetry::kDrawTotal);
    ++telemetry::g_draws;
    ++m_count.draws;
    const DrawResult result = NotifyDraw(DrawKind::Primitive, t, 0, 0, 0, startVertex, primCount);
    if (m_trackUse) NoteUse(startVertex, VertexCount(t, primCount), false);
    if (result == DrawResult::Skip) return D3D_OK;
    RestoreGameState();
    return m_real->DrawPrimitive(t, startVertex, primCount);
}

HRESULT Device9Proxy::DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT baseVertex, UINT minVertex, UINT numVertices,
                                           UINT startIndex, UINT primCount)
{
    telemetry::Scope telemetryScope(telemetry::kDrawTotal);
    ++telemetry::g_draws;
    ++m_count.draws;
    const DrawResult result = NotifyDraw(DrawKind::IndexedPrimitive, t, baseVertex, minVertex, numVertices, startIndex, primCount);
    if (m_trackUse) NoteUse(static_cast<int64_t>(baseVertex) + minVertex, numVertices, true);
    if (result == DrawResult::Skip) return D3D_OK;
    RestoreGameState();
    return m_real->DrawIndexedPrimitive(t, baseVertex, minVertex, numVertices, startIndex, primCount);
}

HRESULT Device9Proxy::DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT primCount, const void* data, UINT stride)
{
    telemetry::Scope telemetryScope(telemetry::kDrawTotal);
    ++telemetry::g_draws;
    ++m_count.draws;
    if (NotifyDraw(DrawKind::PrimitiveUP, t, 0, 0, 0, 0, primCount) == DrawResult::Skip) return D3D_OK;
    RestoreGameState();
    const HRESULT hr = m_real->DrawPrimitiveUP(t, primCount, data, stride);
    m_s.stream[0] = nullptr;
    m_s.offset[0] = m_s.stride[0] = 0;
    m_known.stream[0] = 0;
    return hr;
}

HRESULT Device9Proxy::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT minVertex, UINT numVertices, UINT primCount,
                                             const void* idx, D3DFORMAT idxFmt, const void* data, UINT stride)
{
    telemetry::Scope telemetryScope(telemetry::kDrawTotal);
    ++telemetry::g_draws;
    ++m_count.draws;
    if (NotifyDraw(DrawKind::IndexedPrimitiveUP, t, 0, minVertex, numVertices, 0, primCount) == DrawResult::Skip)
        return D3D_OK;
    RestoreGameState();
    const HRESULT hr = m_real->DrawIndexedPrimitiveUP(t, minVertex, numVertices, primCount, idx, idxFmt, data, stride);
    m_s.stream[0] = nullptr;
    m_s.offset[0] = m_s.stride[0] = 0;
    m_known.stream[0] = 0;
    m_s.indices   = nullptr;
    m_known.indices = 0;
    return hr;
}

HRESULT Device9Proxy::TestCooperativeLevel()
{
    if (removed::Holding()) return D3DERR_DEVICELOST;  // DEVICENOTRESET would have the game reset, which cannot work
    const HRESULT hr = m_real->TestCooperativeLevel();
    if (FAILED(hr)) {
        removed::Failed("TestCooperativeLevel", hr);
        if (removed::Holding()) return D3DERR_DEVICELOST;
    }
    static HRESULT s_last = D3D_OK;
    if (hr != s_last) {
        BDX_INFO("TestCooperativeLevel -> %s (the game resets the device when this is not OK)", HResultName(hr));
        s_last = hr;
    }
    return hr;
}
UINT    Device9Proxy::GetAvailableTextureMem() { return m_real->GetAvailableTextureMem(); }
HRESULT Device9Proxy::EvictManagedResources() { return m_real->EvictManagedResources(); }
HRESULT Device9Proxy::GetDeviceCaps(D3DCAPS9* p) { return m_real->GetDeviceCaps(p); }
HRESULT Device9Proxy::GetDisplayMode(UINT sc, D3DDISPLAYMODE* p) { return m_real->GetDisplayMode(sc, p); }
HRESULT Device9Proxy::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) { return m_real->GetCreationParameters(p); }
HRESULT Device9Proxy::SetCursorProperties(UINT x, UINT y, IDirect3DSurface9* s) { return m_real->SetCursorProperties(x, y, s); }
void    Device9Proxy::SetCursorPosition(int x, int y, DWORD f) { m_real->SetCursorPosition(x, y, f); }
BOOL    Device9Proxy::ShowCursor(BOOL b) { return m_real->ShowCursor(b); }
HRESULT Device9Proxy::CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pp, IDirect3DSwapChain9** sc) { return m_real->CreateAdditionalSwapChain(pp, sc); }
HRESULT Device9Proxy::GetSwapChain(UINT i, IDirect3DSwapChain9** sc) { return m_real->GetSwapChain(i, sc); }
UINT    Device9Proxy::GetNumberOfSwapChains() { return m_real->GetNumberOfSwapChains(); }
HRESULT Device9Proxy::GetBackBuffer(UINT sc, UINT bb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** pp) { return m_real->GetBackBuffer(sc, bb, t, pp); }
HRESULT Device9Proxy::GetRasterStatus(UINT sc, D3DRASTER_STATUS* p) { return m_real->GetRasterStatus(sc, p); }
HRESULT Device9Proxy::SetDialogBoxMode(BOOL b) { return m_real->SetDialogBoxMode(b); }
void    Device9Proxy::SetGammaRamp(UINT sc, DWORD f, const D3DGAMMARAMP* r) { m_real->SetGammaRamp(sc, f, r); }
void    Device9Proxy::GetGammaRamp(UINT sc, D3DGAMMARAMP* r) { m_real->GetGammaRamp(sc, r); }
HRESULT Device9Proxy::CreateTexture(UINT w, UINT h, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DTexture9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateTexture(w, h, l, u, f, p, pp, sh), pp); }
HRESULT Device9Proxy::CreateVolumeTexture(UINT w, UINT h, UINT d, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DVolumeTexture9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateVolumeTexture(w, h, d, l, u, f, p, pp, sh), pp); }
HRESULT Device9Proxy::CreateCubeTexture(UINT e, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DCubeTexture9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateCubeTexture(e, l, u, f, p, pp, sh), pp); }
HRESULT Device9Proxy::CreateVertexBuffer(UINT len, DWORD u, DWORD fvf, D3DPOOL p, IDirect3DVertexBuffer9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateVertexBuffer(len, u, fvf, p, pp, sh), pp); }
HRESULT Device9Proxy::CreateIndexBuffer(UINT len, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DIndexBuffer9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateIndexBuffer(len, u, f, p, pp, sh), pp); }
HRESULT Device9Proxy::CreateRenderTarget(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lock, IDirect3DSurface9** pp, HANDLE* sh)
{
    telemetry::Scope telemetryScope(telemetry::kCreate);
    if (GetConfig().singleSample) { ms = D3DMULTISAMPLE_NONE; q = 0; }
    return m_real->CreateRenderTarget(w, h, f, ms, q, lock, pp, sh);
}
HRESULT Device9Proxy::CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL disc, IDirect3DSurface9** pp, HANDLE* sh)
{
    telemetry::Scope telemetryScope(telemetry::kCreate);
    if (GetConfig().singleSample) { ms = D3DMULTISAMPLE_NONE; q = 0; }
    return m_real->CreateDepthStencilSurface(w, h, f, ms, q, disc, pp, sh);
}
HRESULT Device9Proxy::UpdateSurface(IDirect3DSurface9* s, const RECT* r, IDirect3DSurface9* d, const POINT* pt) { telemetry::Scope telemetryScope(telemetry::kOther); return m_real->UpdateSurface(s, r, d, pt); }
HRESULT Device9Proxy::UpdateTexture(IDirect3DBaseTexture9* s, IDirect3DBaseTexture9* d) { telemetry::Scope telemetryScope(telemetry::kOther); return m_real->UpdateTexture(s, d); }
HRESULT Device9Proxy::GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* d)
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ExtensionManager::Get().DispatchCopySurface(rt, d);
    return m_real->GetRenderTargetData(rt, d);
}
HRESULT Device9Proxy::GetFrontBufferData(UINT sc, IDirect3DSurface9* d) { return m_real->GetFrontBufferData(sc, d); }
HRESULT Device9Proxy::StretchRect(IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const RECT* dr, D3DTEXTUREFILTERTYPE f)
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ExtensionManager::Get().DispatchCopySurface(s, d);
    return m_real->StretchRect(s, sr, d, dr, f);
}
HRESULT Device9Proxy::ColorFill(IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) { telemetry::Scope telemetryScope(telemetry::kOther); return m_real->ColorFill(s, r, c); }
HRESULT Device9Proxy::CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT f, D3DPOOL p, IDirect3DSurface9** pp, HANDLE* sh) { telemetry::Scope telemetryScope(telemetry::kCreate); return m_real->CreateOffscreenPlainSurface(w, h, f, p, pp, sh); }
HRESULT Device9Proxy::GetRenderTarget(DWORD i, IDirect3DSurface9** pp) { ReleaseExtraTargets(); return m_real->GetRenderTarget(i, pp); }
HRESULT Device9Proxy::GetDepthStencilSurface(IDirect3DSurface9** pp) { return m_real->GetDepthStencilSurface(pp); }
HRESULT Device9Proxy::Clear(DWORD c, const D3DRECT* r, DWORD f, D3DCOLOR col, float z, DWORD s)
{
    telemetry::Scope telemetryScope(telemetry::kOther);
    ReleaseExtraTargets();
    ExtensionManager::Get().DispatchClear(f, m_s.rt0, m_s.ds);
    FlushRenderStates();  // the scissor test limits a clear
    return m_real->Clear(c, r, f, col, z, s);
}
HRESULT Device9Proxy::GetTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) { return m_real->GetTransform(s, m); }
HRESULT Device9Proxy::SetViewport(const D3DVIEWPORT9* v)
{
    if (!v || m_inStateBlockRecord) return m_real->SetViewport(v);
    if (Same(kCallTransform, m_known.viewport == m_epoch && memcmp(&m_s.viewport, v, sizeof(*v)) == 0)) return D3D_OK;
    const HRESULT hr = m_real->SetViewport(v);
    if (SUCCEEDED(hr)) m_s.viewport = *v;
    m_known.viewport = SUCCEEDED(hr) ? m_epoch : 0;
    return hr;
}
HRESULT Device9Proxy::GetViewport(D3DVIEWPORT9* v) { return m_real->GetViewport(v); }
HRESULT Device9Proxy::SetMaterial(const D3DMATERIAL9* m) { return m_real->SetMaterial(m); }
HRESULT Device9Proxy::GetMaterial(D3DMATERIAL9* m) { return m_real->GetMaterial(m); }
HRESULT Device9Proxy::GetLight(DWORD i, D3DLIGHT9* l) { return m_real->GetLight(i, l); }
HRESULT Device9Proxy::GetLightEnable(DWORD i, BOOL* e) { return m_real->GetLightEnable(i, e); }
HRESULT Device9Proxy::SetClipPlane(DWORD i, const float* p) { return m_real->SetClipPlane(i, p); }
HRESULT Device9Proxy::GetClipPlane(DWORD i, float* p) { return m_real->GetClipPlane(i, p); }
HRESULT Device9Proxy::SetRenderState(D3DRENDERSTATETYPE s, DWORD v)
{
    const UINT i = static_cast<UINT>(s);
    if (i >= 256 || m_inStateBlockRecord) return m_real->SetRenderState(s, v);
    // Drivers take commands through these three, where repeating a value can mean something.
    const bool command = s == D3DRS_POINTSIZE || s == D3DRS_ADAPTIVETESS_X || s == D3DRS_ADAPTIVETESS_Y;
    if (command) {
        RestoreGameState();
        const HRESULT hr = SendRenderState(i, v);
        if (SUCCEEDED(hr)) m_s.renderStates[i] = v;
        return hr;
    }
    m_s.renderStates[i] = v;
    const bool pending = TestBit(m_renderDirty, i);
    const bool held    = m_known.renderState[i] == m_epoch && m_known.renderValue[i] == v;
    if (pending || held) ++m_count.same[kCallRender];
    if (held) ClearBit(m_renderDirty, i);
    else SetBit(m_renderDirty, i);
    return D3D_OK;
}
HRESULT Device9Proxy::GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) { FlushRenderStates(); return m_real->GetRenderState(s, v); }
HRESULT Device9Proxy::SetClipStatus(const D3DCLIPSTATUS9* c) { return m_real->SetClipStatus(c); }
HRESULT Device9Proxy::GetClipStatus(D3DCLIPSTATUS9* c) { return m_real->GetClipStatus(c); }
HRESULT Device9Proxy::GetTexture(DWORD s, IDirect3DBaseTexture9** pp) { return m_real->GetTexture(s, pp); }
HRESULT Device9Proxy::GetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD* v) { return m_real->GetTextureStageState(s, t, v); }
HRESULT Device9Proxy::SetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v)
{
    const UINT i = static_cast<UINT>(t);
    if (s >= 8 || i >= 33 || m_inStateBlockRecord) return m_real->SetTextureStageState(s, t, v);
    if (Same(kCallStage, m_known.stageStamp[s][i] == m_epoch && m_known.stage[s][i] == v)) return D3D_OK;
    const HRESULT hr = m_real->SetTextureStageState(s, t, v);
    m_known.stage[s][i]      = v;
    m_known.stageStamp[s][i] = SUCCEEDED(hr) ? m_epoch : 0;
    return hr;
}
HRESULT Device9Proxy::GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) { FlushSamplers(); return m_real->GetSamplerState(s, t, v); }
HRESULT Device9Proxy::SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v)
{
    const UINT i = static_cast<UINT>(t);
    if (s >= 16 || i >= 14 || m_inStateBlockRecord) return m_real->SetSamplerState(s, t, v);
    const uint16_t bit     = static_cast<uint16_t>(1u << i);
    const bool     pending = (m_samplerDirty[s] & bit) != 0;
    const bool     held    = m_known.samplerStamp[s][i] == m_epoch && m_known.sampler[s][i] == v;
    m_sampler[s][i] = v;
    if (pending || held) ++m_count.same[kCallSampler];
    if (held) {
        m_samplerDirty[s] = static_cast<uint16_t>(m_samplerDirty[s] & ~bit);
        if (!m_samplerDirty[s]) m_samplersDirty &= ~(1u << s);
    } else {
        m_samplerDirty[s] = static_cast<uint16_t>(m_samplerDirty[s] | bit);
        m_samplersDirty |= 1u << s;
    }
    return D3D_OK;
}
HRESULT Device9Proxy::ValidateDevice(DWORD* n) { RestoreGameState(); return m_real->ValidateDevice(n); }
HRESULT Device9Proxy::SetPaletteEntries(UINT n, const PALETTEENTRY* e) { return m_real->SetPaletteEntries(n, e); }
HRESULT Device9Proxy::GetPaletteEntries(UINT n, PALETTEENTRY* e) { return m_real->GetPaletteEntries(n, e); }
HRESULT Device9Proxy::SetCurrentTexturePalette(UINT n) { return m_real->SetCurrentTexturePalette(n); }
HRESULT Device9Proxy::GetCurrentTexturePalette(UINT* n) { return m_real->GetCurrentTexturePalette(n); }
HRESULT Device9Proxy::SetScissorRect(const RECT* r) { return m_real->SetScissorRect(r); }
HRESULT Device9Proxy::GetScissorRect(RECT* r) { return m_real->GetScissorRect(r); }
HRESULT Device9Proxy::SetSoftwareVertexProcessing(BOOL b) { return m_real->SetSoftwareVertexProcessing(b); }
BOOL    Device9Proxy::GetSoftwareVertexProcessing() { return m_real->GetSoftwareVertexProcessing(); }
HRESULT Device9Proxy::SetNPatchMode(float n) { return m_real->SetNPatchMode(n); }
float   Device9Proxy::GetNPatchMode() { return m_real->GetNPatchMode(); }
HRESULT Device9Proxy::ProcessVertices(UINT s, UINT d, UINT c, IDirect3DVertexBuffer9* b, IDirect3DVertexDeclaration9* decl, DWORD f) { RestoreGameState(); return m_real->ProcessVertices(s, d, c, b, decl, f); }
HRESULT Device9Proxy::CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** pp) { telemetry::Scope telemetryScope(telemetry::kCreate); return Created(m_real->CreateVertexDeclaration(e, pp), pp); }
HRESULT Device9Proxy::GetVertexDeclaration(IDirect3DVertexDeclaration9** pp) { return m_real->GetVertexDeclaration(pp); }
HRESULT Device9Proxy::GetFVF(DWORD* f) { return m_real->GetFVF(f); }
HRESULT Device9Proxy::GetVertexShader(IDirect3DVertexShader9** pp) { RestoreGameState(); return m_real->GetVertexShader(pp); }
HRESULT Device9Proxy::GetVertexShaderConstantF(UINT s, float* d, UINT c) { FlushVertexConstants(); return m_real->GetVertexShaderConstantF(s, d, c); }
HRESULT Device9Proxy::SetVertexShaderConstantI(UINT s, const int* d, UINT c) { return m_real->SetVertexShaderConstantI(s, d, c); }
HRESULT Device9Proxy::GetVertexShaderConstantI(UINT s, int* d, UINT c) { return m_real->GetVertexShaderConstantI(s, d, c); }
HRESULT Device9Proxy::SetVertexShaderConstantB(UINT s, const BOOL* d, UINT c) { return m_real->SetVertexShaderConstantB(s, d, c); }
HRESULT Device9Proxy::GetVertexShaderConstantB(UINT s, BOOL* d, UINT c) { return m_real->GetVertexShaderConstantB(s, d, c); }
HRESULT Device9Proxy::GetStreamSource(UINT n, IDirect3DVertexBuffer9** pp, UINT* o, UINT* s) { return m_real->GetStreamSource(n, pp, o, s); }
HRESULT Device9Proxy::SetStreamSourceFreq(UINT n, UINT s) { if (s != 1) m_hiddenStreams = true; return m_real->SetStreamSourceFreq(n, s); }
HRESULT Device9Proxy::GetStreamSourceFreq(UINT n, UINT* s) { return m_real->GetStreamSourceFreq(n, s); }
HRESULT Device9Proxy::GetIndices(IDirect3DIndexBuffer9** pp) { return m_real->GetIndices(pp); }
HRESULT Device9Proxy::GetPixelShader(IDirect3DPixelShader9** pp) { RestoreGameState(); return m_real->GetPixelShader(pp); }
HRESULT Device9Proxy::GetPixelShaderConstantF(UINT s, float* d, UINT c) { RestoreGameState(); return m_real->GetPixelShaderConstantF(s, d, c); }
HRESULT Device9Proxy::SetPixelShaderConstantI(UINT s, const int* d, UINT c) { return m_real->SetPixelShaderConstantI(s, d, c); }
HRESULT Device9Proxy::GetPixelShaderConstantI(UINT s, int* d, UINT c) { return m_real->GetPixelShaderConstantI(s, d, c); }
HRESULT Device9Proxy::SetPixelShaderConstantB(UINT s, const BOOL* d, UINT c) { return m_real->SetPixelShaderConstantB(s, d, c); }
HRESULT Device9Proxy::GetPixelShaderConstantB(UINT s, BOOL* d, UINT c) { return m_real->GetPixelShaderConstantB(s, d, c); }
HRESULT Device9Proxy::DrawRectPatch(UINT h, const float* s, const D3DRECTPATCH_INFO* i) { RestoreGameState(); return m_real->DrawRectPatch(h, s, i); }
HRESULT Device9Proxy::DrawTriPatch(UINT h, const float* s, const D3DTRIPATCH_INFO* i) { RestoreGameState(); return m_real->DrawTriPatch(h, s, i); }
HRESULT Device9Proxy::DeletePatch(UINT h) { return m_real->DeletePatch(h); }
HRESULT Device9Proxy::CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** pp) { return m_real->CreateQuery(t, pp); }


// Render thread, [Renderer] RenderThread=1. The game gets a FrontDevice: it writes each call into a ring and returns; one
// thread takes them out in the same order and makes them on the Device9Proxy, with everything that hangs from it (ray
// tracing capture, submission, post-processing, Present). The game's own work and the device's then overlap.
//
// What keeps the picture the same:
// - Order. One ring, one reader. Calls that return something of the device wait until the ring is empty.
// - Memory. Vertices, constants and rectangles are copied into the ring. Locks reach the runtime's resources directly, so
//   the resources' vtables are hooked: a buffer the queue still needs is written in a copy that goes through the ring
//   (staging), any other resource waits for the last queued draw that used it.
// - Lifetime. A queued or bound object is referenced until the reader has replaced it.
// - One frame at most waits in the ring: Present returns when the previous one is done.
namespace {

class FrontDevice;
std::atomic<FrontDevice*> g_front{nullptr};

DWORD ThreadId() { return GetCurrentThreadId(); }

// The runtime's methods behind the hooks, by the vtable they were found in.
struct HookedTable {
    void** table = nullptr;
    void*  original[21] = {};
};
HookedTable      g_tables[32];
std::atomic<int> g_tableCount{0};
std::mutex       g_tableMutex;

template <typename F>
F Original(void* object, int slot)
{
    void** const table = *static_cast<void***>(object);
    const int count = g_tableCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i)
        if (g_tables[i].table == table && g_tables[i].original[slot]) return reinterpret_cast<F>(g_tables[i].original[slot]);
    return reinterpret_cast<F>(table[slot]);  // never hooked
}

// The runtime locks its own resources through the same tables, for one when it frees a state block, and holds the device's
// lock meanwhile. A hook that waited there for the render thread would wait forever: such calls go straight on.
std::atomic<uintptr_t> g_runtimeBegin{0}, g_runtimeEnd{0};
bool FromRuntime(void* caller)
{
    const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
    return at >= g_runtimeBegin.load(std::memory_order_relaxed) && at < g_runtimeEnd.load(std::memory_order_relaxed);
}
bool FindRuntime(void* function)  // under g_tableMutex
{
    if (g_runtimeEnd) return true;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(function), &module)) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    g_runtimeBegin = base;
    g_runtimeEnd   = base + nt->OptionalHeader.SizeOfImage;
    return true;
}

// Places in other people's code where a call may be answered without the device, because the code after it was read:
// recognised by the bytes around the return address, so another version of that code simply gets the usual call.
bool SameBytes(uintptr_t at, const uint8_t* bytes, size_t count) { return memcmp(reinterpret_cast<const void*>(at), bytes, count) == 0; }
struct CallSite {
    std::atomic<uintptr_t> found{0};
    template <typename Check>
    bool Is(void* caller, Check check)
    {
        const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
        if (at == found.load(std::memory_order_relaxed)) return true;
        if (!check(at)) return false;
        found.store(at, std::memory_order_relaxed);
        return true;
    }
};
bool FromGame(void* caller)
{
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    static const uintptr_t size = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew)->OptionalHeader.SizeOfImage;
    return reinterpret_cast<uintptr_t>(caller) - base < size;
}
// D3DX, an effect's texture changes: old->Release(), and the count it returns is not looked at.
//     call [ecx+8] / and [edi+4], 0 / mov [edi+4], ebx
bool FromEffectTexture(void* caller)
{
    static CallSite site;
    return site.Is(caller, [](uintptr_t at) {
        static const uint8_t before[] = {0xFF, 0x51, 0x08}, after[] = {0x83, 0x67, 0x04, 0x00, 0x89, 0x5F, 0x04};
        if (!SameBytes(at, after, sizeof(after)) || !SameBytes(at - sizeof(before), before, sizeof(before))) return false;
        HMODULE module = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(at), &module)) return false;
        const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        const wchar_t* name = wcsrchr(path, L'\\');
        return _wcsnicmp(name ? name + 1 : path, L"d3dx9_", 6) == 0;
    });
}
// The game, an index buffer is filled: Lock(0, n, &to, 0), memcpy(to, from, n), Unlock. Every byte asked for is written.
bool FromIndexFill(void* caller)
{
    static CallSite site;
    return FromGame(caller) && site.Is(caller, [](uintptr_t at) {
        static const uint8_t after[] = {0x85, 0xC0, 0x7C, 0x27, 0x8B, 0x4C, 0x24, 0x2C, 0x8B, 0x54, 0x24, 0x40, 0x53, 0x51, 0x52, 0xE8};
        return SameBytes(at, after, sizeof(after));
    });
}

// The game, part of a shared vertex buffer: Lock(offset, n, &to, flags), copies the n bytes to memory of its own, fills in a
// mesh there, and later copies all n back and unlocks.
//     push eax / mov eax, [ecx+2Ch] / mov [esp+20h], 0 / call eax / test eax, eax / jge +9 / pop.. / ret 10h / ...
bool FromMeshFill(void* caller)
{
    static CallSite site;
    return FromGame(caller) && site.Is(caller, [](uintptr_t at) {
        static const uint8_t before[] = {0x50, 0x8B, 0x41, 0x2C, 0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xD0},
                             after[]  = {0x85, 0xC0, 0x7D, 0x09, 0x5F, 0x5E, 0x33, 0xC0, 0x5D, 0x59, 0xC2, 0x10, 0x00, 0x53, 0x8D, 0x5E, 0x50, 0x53, 0xFF, 0x15};
        return SameBytes(at, after, sizeof(after)) && SameBytes(at - sizeof(before), before, sizeof(before));
    });
}

struct SlotHook { int slot; void* function; };

bool HookTable(void* object, std::initializer_list<SlotHook> hooks)
{
    void** const table = *static_cast<void***>(object);
    const int known = g_tableCount.load(std::memory_order_acquire);
    for (int i = 0; i < known; ++i) if (g_tables[i].table == table) return true;
    std::lock_guard<std::mutex> lock(g_tableMutex);
    const int count = g_tableCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) if (g_tables[i].table == table) return true;
    if (count == static_cast<int>(std::size(g_tables))) return false;
    if (!FindRuntime(table[hooks.begin()->slot])) return false;
    HookedTable& entry = g_tables[count];
    entry.table = table;
    for (const SlotHook& h : hooks) entry.original[h.slot] = table[h.slot];
    g_tableCount.store(count + 1, std::memory_order_release);
    for (const SlotHook& h : hooks) {
        DWORD old = 0, unused = 0;
        if (!VirtualProtect(&table[h.slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
        InterlockedExchangePointer(&table[h.slot], h.function);
        VirtualProtect(&table[h.slot], sizeof(void*), old, &unused);
    }
    return true;
}

using PFN_BufferLock   = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, UINT, void**, DWORD);
using PFN_BufferUnlock = HRESULT(STDMETHODCALLTYPE*)(void*);
using PFN_Release      = ULONG(STDMETHODCALLTYPE*)(void*);
using PFN_GetDesc      = HRESULT(STDMETHODCALLTYPE*)(void*, void*);
using PFN_GetDevice    = HRESULT(STDMETHODCALLTYPE*)(void*, IDirect3DDevice9**);
using PFN_LockRect     = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_LockFace     = HRESULT(STDMETHODCALLTYPE*)(void*, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_LockBox      = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, D3DLOCKED_BOX*, const D3DBOX*, DWORD);
using PFN_LockSurface  = HRESULT(STDMETHODCALLTYPE*)(void*, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_GetDC        = HRESULT(STDMETHODCALLTYPE*)(void*, HDC*);
using PFN_ReleaseDC    = HRESULT(STDMETHODCALLTYPE*)(void*, HDC);
using PFN_UnlockRect   = HRESULT(STDMETHODCALLTYPE*)(void*, UINT);  // of a texture; a volume texture's is the same
using PFN_UnlockFace   = HRESULT(STDMETHODCALLTYPE*)(void*, D3DCUBEMAP_FACES, UINT);
using PFN_UnlockSurface = HRESULT(STDMETHODCALLTYPE*)(void*);
using PFN_QueryIssue   = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD);
using PFN_QueryData    = HRESULT(STDMETHODCALLTYPE*)(void*, void*, DWORD, DWORD);
enum : int { kSlotRelease = 2, kSlotGetDevice = 3, kSlotIssue = 6, kSlotGetData = 7, kSlotLock = 11, kSlotUnlock = 12, kSlotGetDesc = 13, kSlotLockSurface = 13, kSlotUnlockSurface = 14, kSlotGetDC = 15, kSlotReleaseDC = 16, kSlotLockTexture = 19, kSlotUnlockTexture = 20 };

UINT VerticesOf(D3DPRIMITIVETYPE type, UINT primitives)
{
    switch (type) {
    case D3DPT_POINTLIST:     return primitives;
    case D3DPT_LINELIST:      return primitives * 2;
    case D3DPT_LINESTRIP:     return primitives + 1;
    case D3DPT_TRIANGLELIST:  return primitives * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:   return primitives + 2;
    default:                  return 0;
    }
}

// Bytes the reader must still pass before `use` is behind it; 0: done. Positions wrap around at 4 GB, so a use from long ago
// can look like one ahead. A real one is never ahead of what was written.
constexpr uint32_t Pending(uint32_t use, uint32_t tail, uint32_t write) { return use - tail <= write - tail ? use - tail : 0; }
static_assert(Pending(150, 100, 200) == 50 && Pending(200, 100, 200) == 100, "queued");
static_assert(Pending(100, 100, 200) == 0 && Pending(90, 100, 200) == 0, "passed");
static_assert(Pending(0, 0x90000000u, 0x90000100u) == 0, "never used, more than 2 GB later");
static_assert(Pending(0x10u, 0xFFFFFFF0u, 0x20u) == 0x20 && Pending(0xFFFFFFE0u, 0xFFFFFFF0u, 0x20u) == 0, "across the wrap");

template <typename T>
void AddRefTo(T* object) { if (object) object->AddRef(); }

class FrontDevice final : public IDirect3DDevice9 {
public:
    // ------------------------------------------------------------------------------------------------ ring
    struct Node {
        void (*run)(Node*, FrontDevice&);  // null: nothing here, the ring starts over
        uint32_t size;
    };
    static constexpr uint32_t kRing       = 8u << 20;
    static constexpr uint32_t kMaxPayload = 1u << 20;
    static constexpr uint32_t kStart      = 0u - (1u << 20);  // the wrap comes in the first seconds, not after hours
    static constexpr UINT     kTextures = 16, kStreams = 16;
    static constexpr ULONGLONG kStuckMs = 8000;    // one command that takes this long is worth a line in the log
    static constexpr ULONGLONG kGiveUpMs = 20000;  // and this long: it waits for the one who waits for it

    explicit FrontDevice(Device9Proxy* device) : m_px(device), m_owner(ThreadId())
    {
        QueryPerformanceFrequency(&m_frequency);
        m_ring = static_cast<uint8_t*>(VirtualAlloc(nullptr, kRing, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        m_work = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_ring || !m_work || !m_done) return;
        const bool lab = getenv("ARC_TEST") != nullptr;
        if ((lab && getenv("ARC_SUBMIT")) || GetConfig().GetInt("Renderer", "RenderThreadLog", 0) != 0) {
            const std::wstring path = lab ? std::wstring(L"renderthread.csv") : GameDirectory() + L"renderthread.csv";
            if (_wfopen_s(&m_csv, path.c_str(), L"w") != 0) BDX_WARN("Render thread: renderthread.csv cannot be written");
            if (m_csv) fprintf(m_csv, "frame,frame_ms,game_ms,present_wait_ms,sync_wait_ms,device_busy_ms,device_frame_ms,commands,draws,ring_kb,syncs,lock_waits,staged_locks,staged_kb,pace_ms,game_mcycles,device_wait_ms,qpc\n");
        }
        m_preload.Init(GetConfig().GetInt("Renderer", "PreloadMs", 0));
        if (m_preload.On()) BDX_INFO("Render thread: loads new managed resources ahead of their first draw, up to %d ms of a frame", GetConfig().GetInt("Renderer", "PreloadMs", 0));
        m_avoid = static_cast<uint32_t>(GetConfig().GetInt("Renderer", "AvoidLock", 0)) & kAvoidAll;
        if (m_avoid) BDX_INFO("Render thread: the game's thread keeps out of Direct3D's lock (AvoidLock=%u)", m_avoid);
        if (m_avoid & kAvoidStops) m_px->TrackUse();
        m_skipSame = GetConfig().GetInt("Renderer", "SkipSameIndices", 0) != 0;
        BDX_INFO("Render thread: writes to index buffers that change nothing are %s", m_skipSame ? "left out (SkipSameIndices=1)" : "sent (SkipSameIndices=0)");
        DWORD id = 0;
        m_thread   = CreateThread(nullptr, 0, &ThreadMain, this, CREATE_SUSPENDED, &id);
        m_workerId = id;
    }
    bool Start()
    {
        if (!m_thread) return false;
        g_front.store(this, std::memory_order_release);
        hang::SetSource(&TellState, this);
        ResumeThread(m_thread);
        return true;
    }
    // Only for a front that never started.
    void Discard() { delete this; }

    bool OnWorker() const { return ThreadId() == m_workerId; }
    // The thread that records, not one that only loads resources.
    bool Recording() const { return ThreadId() == m_owner; }

    static DWORD WINAPI ThreadMain(void* self)
    {
        pace::Join(pace::Role::Render);
        static_cast<FrontDevice*>(self)->Work();
        return 0;
    }

    static bool Reached(uint32_t tail, uint32_t position) { return static_cast<int32_t>(tail - position) >= 0; }

    void TellWaiter(uint32_t tail)
    {
        if (m_armed.load(std::memory_order_relaxed) && Reached(tail, m_waitFor.load(std::memory_order_relaxed)) && m_armed.exchange(false)) SetEvent(m_done);
    }

    void Work()
    {
        Presenter::Get().SetIdler();
        uint32_t tail = m_tail.load(std::memory_order_relaxed);
        long long idleSince = Now();
        for (;;) {
            uint32_t head = m_head.load(std::memory_order_acquire);
            if (tail == head) {
                std::atomic_thread_fence(std::memory_order_seq_cst);
                TellWaiter(tail);
                // A frame waits to be handed in (LateFlush): not much later than right behind its present.
                for (int i = Presenter::Get().Owes() ? 2700 : 0; i < 3000 && tail == head; ++i) {
                    YieldProcessor();
                    head = m_head.load(std::memory_order_acquire);
                }
                if (tail == head) {
                    if (m_stop.load(std::memory_order_acquire)) return;
                    if (Presenter::Get().Owes()) {  // work, not idling: the times must not hide it
                        const long long from = Now();
                        queuetrace::IdleTo();
                        Presenter::Get().Idle();
                        queuetrace::IdleFrom();
                        idleSince += Now() - from;
                    }
                    while (tail == m_head.load(std::memory_order_acquire) && PreloadOne()) {}
                    m_sleeping.store(true, std::memory_order_seq_cst);
                    if (m_head.load(std::memory_order_seq_cst) == tail) WaitForSingleObject(m_work, 50);
                    m_sleeping.store(false, std::memory_order_seq_cst);
                    continue;
                }
            }
            const long long start = Now();
            m_idleTicks += start - idleSince;
            queuetrace::IdleTo();
            while (tail != head) {
                Node* n = reinterpret_cast<Node*>(m_ring + (tail & (kRing - 1)));
                const uint32_t size = n->size;
                if (n->run) n->run(n, *this);
                tail += size;
                m_tail.store(tail, std::memory_order_release);
                TellWaiter(tail);
            }
            idleSince = Now();
            queuetrace::IdleFrom();
        }
    }

    // Render thread, ring empty. One resource at a time: a call recorded meanwhile waits for no more than that.
    bool PreloadOne()
    {
        if (m_serial || !m_preload.Step()) return false;
        if (++m_preloadSteps % 32) return true;
        MEMORYSTATUSEX m = {sizeof(m)};
        if (!GlobalMemoryStatusEx(&m) || m.ullAvailVirtual >= kPreloadRoom) return true;
        BDX_WARN("Render thread: %llu MB of address space left, no more loading ahead", m.ullAvailVirtual >> 20);
        m_preload.TurnOff();
        return false;
    }

    // After whatever makes the reader's work worth starting: it may be asleep.
    void Wake()
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (m_sleeping.load(std::memory_order_relaxed)) SetEvent(m_work);
    }

    // The game's thread owns the window. A thread that waits here must still answer messages sent to it, or a Present that
    // sends one would never finish.
    void WaitFor(uint32_t position)
    {
        if (Reached(m_tail.load(std::memory_order_acquire), position)) return;
        Wake();
        for (int i = 0; i < 2000; ++i) {
            if (Reached(m_tail.load(std::memory_order_acquire), position)) return;
            YieldProcessor();
        }
        const HANDLE handles[2] = {m_done, m_thread};
        uint32_t seen = m_tail.load(std::memory_order_relaxed);
        ULONGLONG moved = GetTickCount64();
        bool told = false;
        for (;;) {
            m_waitFor.store(position, std::memory_order_relaxed);
            m_armed.store(true, std::memory_order_seq_cst);
            if (Reached(m_tail.load(std::memory_order_seq_cst), position)) break;
            const DWORD r = MsgWaitForMultipleObjectsEx(2, handles, 10, QS_SENDMESSAGE, 0);
            if (r == WAIT_OBJECT_0 + 1) { m_dead = true; break; }  // the process is ending
            if (r == WAIT_TIMEOUT && !told) {
                const uint32_t tail = m_tail.load(std::memory_order_relaxed);
                const ULONGLONG now = GetTickCount64();
                if (tail != seen) { seen = tail; moved = now; }
                else if (now - moved > kStuckMs) {
                    told = true;
                    BDX_ERROR("Render thread: stands still for %llu ms, the game's thread waits for it", now - moved);
                    TellStuck();
                }
            }
            if (r == WAIT_OBJECT_0 + 2) {
                MSG msg;
                PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | (QS_SENDMESSAGE << 16));
            }
        }
        m_armed.store(false, std::memory_order_relaxed);
    }

    void Drain(const char* why)
    {
        if (OnWorker()) return;
        const long long start = Now();
        WaitFor(m_write);
        m_syncTicks += Now() - start;
        ++m_syncs;
        Count(why);
    }

    Node* Reserve(uint32_t size)
    {
        for (;;) {
            const uint32_t at    = m_write & (kRing - 1);
            const uint32_t rest  = kRing - at;
            const uint32_t need  = size <= rest ? size : rest + size;
            if (m_write + need - m_tail.load(std::memory_order_acquire) > kRing) {
                WaitFor(m_write + need - kRing);
                if (!m_dead) continue;  // a message answered meanwhile may have recorded something
            }
            if (size <= rest) return reinterpret_cast<Node*>(m_ring + at);
            Node* skip = reinterpret_cast<Node*>(m_ring + at);
            skip->run  = nullptr;
            skip->size = rest;
            m_write += rest;
            m_head.store(m_write, std::memory_order_release);
        }
    }

    // f(front, payload) runs on the render thread; it returns the HRESULT the game no longer sees.
    template <typename F>
    HRESULT Record(F f, const void* data = nullptr, uint32_t bytes = 0, const void* more = nullptr, uint32_t moreBytes = 0)
    {
        struct Call : Node { F f; explicit Call(const F& g) : Node{}, f(g) {} };
        static_assert(std::is_trivially_copyable<F>::value && std::is_trivially_destructible<F>::value, "the ring never destroys anything");
        static_assert(alignof(Call) <= 16, "alignment of the ring");
        const uint32_t size = (static_cast<uint32_t>(sizeof(Call)) + bytes + moreBytes + 15u) & ~15u;
        Call* c = new (Reserve(size)) Call(f);
        uint8_t* payload = reinterpret_cast<uint8_t*>(c + 1);
        if (bytes) memcpy(payload, data, bytes);
        if (moreBytes) memcpy(payload + bytes, more, moreBytes);
        c->size = size;
        c->run  = [](Node* n, FrontDevice& self) {
            Call* call = static_cast<Call*>(n);
            const HRESULT hr = call->f(self, reinterpret_cast<const uint8_t*>(call + 1));
            if (FAILED(hr)) self.NoteFailure(hr);
        };
        m_write += size;
        m_ringBytes += size;
        ++m_commands;
        m_head.store(m_write, std::memory_order_release);
        if (m_serial) WaitFor(m_write);
        return D3D_OK;
    }

    void NoteFailure(HRESULT hr)
    {
        if (m_failures++ < 16) {
            BDX_WARN("Render thread: a call the game was told had worked failed: %s", HResultName(hr));
            removed::Failed("a recorded call", hr);
        }
    }

    // True when the call must go straight to the device: a state block is being recorded, or the reader is gone.
    bool Direct()
    {
        const DWORD id = ThreadId();
        if (id != m_owner) {
            // The game itself takes care that two threads never draw at once: whoever draws now records.
            if (m_ownerChanges++ < 8) BDX_WARN("Render thread: the game now draws from thread %lu, before from %lu", id, m_owner.load());
            m_owner = id;
        }
        return m_stateBlock || m_dead;
    }

    // ------------------------------------------------------------------------------------------------ use of resources
    static uint32_t UseSlot(const void* object)
    {
        const uint32_t a = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(object));
        return (a * 2654435761u) >> 16;
    }
    // The queue needs the object until this point.
    // The later of two positions stays: a buffer unbound after its last draw may have been written to behind that draw.
    void MarkUse(const void* object, uint32_t position)
    {
        if (!object) return;
        uint32_t& last = m_lastUse[UseSlot(object)];
        if (m_write - position < m_write - last) last = position;
    }
    void MarkSurface(IDirect3DSurface9* surface, uint32_t position)
    {
        if (!surface) return;
        MarkUse(surface, position);
        IDirect3DBaseTexture9* texture = nullptr;
        if (SUCCEEDED(surface->GetContainer(__uuidof(IDirect3DBaseTexture9), reinterpret_cast<void**>(&texture))) && texture) {
            MarkUse(texture, position);
            texture->Release();
        }
    }
    uint32_t LastUse(const void* object, bool texture) const
    {
        const uint32_t tail = m_tail.load(std::memory_order_acquire);
        const uint32_t use = m_lastUse[UseSlot(object)];
        bool bound = false;
        if (texture) {
            bound = m_texturesForeign != 0;
            for (UINT i = 0; i < kTextures && !bound; ++i) bound = m_textures[i] == object;
        } else {
            bound = m_buffersForeign != 0;
            for (UINT i = 0; i < kStreams && !bound; ++i) bound = m_streams[i].buffer == object;
            bound = bound || m_indices == object;
        }
        return bound && Pending(m_lastDraw, tail, m_write) > Pending(use, tail, m_write) ? m_lastDraw : use;
    }
    bool Busy(uint32_t use) const { return Pending(use, m_tail.load(std::memory_order_acquire), m_write) != 0; }

    // Source or target of a copy. Which texture a surface belongs to is something only the runtime can say, behind its lock,
    // and the copies come several times per frame while the render thread sits in that lock. So the copy is noted for all
    // textures that can take part in one, and whoever locks such a texture (nearly nobody does) waits for the last copy.
    void MarkCopied(IDirect3DSurface9* surface)
    {
        if (!(m_avoid & kAvoidCopies)) return MarkSurface(surface, m_write);
        MarkUse(surface, m_write);
        m_lastCopy = m_write;
        ++m_avoided.copies;
    }
    void WaitForCopies(IDirect3DBaseTexture9* texture, const char* why)
    {
        if (!(m_avoid & kAvoidCopies) || !Recording() || !Busy(m_lastCopy)) return;
        D3DSURFACE_DESC desc = {};
        const D3DRESOURCETYPE type = texture->GetType();
        const HRESULT hr = type == D3DRTYPE_TEXTURE ? static_cast<IDirect3DTexture9*>(texture)->GetLevelDesc(0, &desc)
                         : type == D3DRTYPE_CUBETEXTURE ? static_cast<IDirect3DCubeTexture9*>(texture)->GetLevelDesc(0, &desc) : D3DERR_INVALIDCALL;
        if (type == D3DRTYPE_VOLUMETEXTURE || (SUCCEEDED(hr) && desc.Pool != D3DPOOL_DEFAULT)) return;  // no copy can touch it
        const long long start = Now();
        WaitFor(m_lastCopy);
        m_syncTicks += Now() - start;
        ++m_lockWaits;
        Count(why);
    }

    // Before the game touches a texture, surface or query of its own.
    void WaitForUse(void* object, bool texture, const char* why)
    {
        if (!Recording()) return;
        const uint32_t use = LastUse(object, texture);
        if (!Busy(use)) return;
        const long long start = Now();
        WaitFor(use);
        m_syncTicks += Now() - start;
        ++m_lockWaits;
        Count(why);
    }
    void WaitForSurface(IDirect3DSurface9* surface, const char* why)
    {
        if (!Recording()) return;
        IDirect3DBaseTexture9* texture = nullptr;
        if (SUCCEEDED(surface->GetContainer(__uuidof(IDirect3DBaseTexture9), reinterpret_cast<void**>(&texture))) && texture) {
            WaitForUse(texture, true, why);
            WaitForCopies(texture, why);
            texture->Release();
        }
        WaitForUse(surface, true, why);
    }

    // ------------------------------------------------------------------------------------------------ buffers
    struct Staging {
        std::unique_ptr<uint8_t[]> bytes;  // null: only counted so far
        UINT  size = 0;
        int   conflicts = 0;
        int   locks = 0;
        DWORD holder = 0;         // the thread that has it locked
        bool  outdated = false;   // a loader thread wrote to the buffer meanwhile: gone with the last Unlock
        UINT  offset = 0, count = 0;
        DWORD flags = 0;
        bool     shared = false;  // made by CopyShared: counted in m_sharedBytes, and may be thrown away
        uint32_t used = 0;
        // A managed index buffer: what it holds once the queue is empty. Nothing but a Lock can change one.
        std::unique_ptr<uint8_t[]> sent;
    };
    void Forget(std::unordered_map<void*, Staging>::iterator it)  // under m_stagingMutex
    {
        if (it->second.shared) m_sharedBytes -= it->second.size;
        if (it->second.sent) m_sentBytes -= it->second.size;
        m_staging.erase(it);
    }

    // Loader threads lock the buffer itself, not a copy. While one of them writes there, and after it wrote, a copy read
    // before is not what the buffer holds. All under m_stagingMutex.
    struct Held { void* buffer; DWORD thread; };
    bool HeldByLoader(const void* buffer) const
    {
        return std::any_of(m_loaderHeld.begin(), m_loaderHeld.end(), [&](const Held& h) { return h.buffer == buffer; });
    }
    bool DropHeld(const void* buffer, DWORD thread)
    {
        const auto it = std::find_if(m_loaderHeld.begin(), m_loaderHeld.end(), [&](const Held& h) { return h.buffer == buffer && h.thread == thread; });
        if (it == m_loaderHeld.end()) return false;
        m_loaderHeld.erase(it);
        return true;
    }
    void LoaderLocks(void* buffer)
    {
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        m_loaderHeld.push_back({buffer, ThreadId()});
        ++m_loaderLocks;
        const auto it = m_staging.find(buffer);
        if (it == m_staging.end()) return;
        // Another thread may be writing into that memory at this moment: then it stays until that one's Unlock.
        if (it->second.locks) it->second.outdated = true;
        else Forget(it);
    }

    // Render thread, a managed buffer. Its Lock stops Direct3D's own worker and waits until that has done all it was given,
    // if any of that touches the buffer; and a buffer that meshes share is always touched. D3DLOCK_NOOVERWRITE says that
    // nothing under way needs these bytes, and then there is no stop. It is said only when it is true: no draw has used them
    // for more frames than can be under way.
    HRESULT UploadManaged(void* buffer, UINT offset, UINT size, DWORD flags, const void* data)
    {
        if ((m_avoid & kAvoidStops) && !flags) {
            if (m_px->Quiet(buffer, offset, size)) {
                const HRESULT hr = Upload(buffer, offset, size, D3DLOCK_NOOVERWRITE, data);
                if (SUCCEEDED(hr)) {
                    m_stopsAvoided.fetch_add(1, std::memory_order_relaxed);
                    return hr;
                }
            }
            m_stopsMade.fetch_add(1, std::memory_order_relaxed);
        }
        return Upload(buffer, offset, size, flags, data);
    }

    static HRESULT Upload(void* buffer, UINT offset, UINT size, DWORD flags, const void* data)
    {
        void* to = nullptr;
        const HRESULT hr = Original<PFN_BufferLock>(buffer, kSlotLock)(buffer, offset, size, &to, flags);
        if (FAILED(hr)) return hr;
        memcpy(to, data, size);
        return Original<PFN_BufferUnlock>(buffer, kSlotUnlock)(buffer);
    }

    void Track(void* buffer, UINT size, bool dynamic)
    {
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        if (const auto it = m_staging.find(buffer); it != m_staging.end()) Forget(it);  // the address may be one a freed buffer had
        m_loaderHeld.erase(std::remove_if(m_loaderHeld.begin(), m_loaderHeld.end(), [&](const Held& h) { return h.buffer == buffer; }), m_loaderHeld.end());
        if (!dynamic || size > kMaxStaged) return;
        Staging& s = m_staging[buffer];
        s.size  = size;
        s.bytes = std::make_unique<uint8_t[]>(size);
        m_hasStaging = true;
    }

    // What a buffer is, noted where it is made: the runtime's own answer waits for its lock.
    struct BufferDesc {
        union { D3DVERTEXBUFFER_DESC vertex; D3DINDEXBUFFER_DESC index; };
        bool indices;
        bool untouched;  // nothing was written to it yet
        UINT    Size() const { return indices ? index.Size : vertex.Size; }
        D3DPOOL Pool() const { return indices ? index.Pool : vertex.Pool; }
        DWORD   Usage() const { return indices ? index.Usage : vertex.Usage; }
    };
    void NoteDesc(IDirect3DResource9* buffer)
    {
        if (!(m_avoid & (kAvoidDescs | kAvoidWrites | kAvoidStops))) return;
        BufferDesc d = {};
        d.indices   = buffer->GetType() == D3DRTYPE_INDEXBUFFER;
        d.untouched = true;
        const HRESULT hr = Original<PFN_GetDesc>(buffer, kSlotGetDesc)(buffer, d.indices ? static_cast<void*>(&d.index) : &d.vertex);
        std::lock_guard<std::mutex> lock(m_descMutex);
        if (SUCCEEDED(hr)) m_descs[buffer] = d;
        else m_descs.erase(buffer);  // the address may be one a freed buffer had
    }
    bool FindDesc(void* buffer, BufferDesc* out)
    {
        std::lock_guard<std::mutex> lock(m_descMutex);
        const auto it = m_descs.find(buffer);
        if (it == m_descs.end()) return false;
        *out = it->second;
        return true;
    }

    void Touch(void* buffer)
    {
        std::lock_guard<std::mutex> lock(m_descMutex);
        if (const auto it = m_descs.find(buffer); it != m_descs.end()) it->second.untouched = false;
    }

    // The game is about to fill part of a buffer that many meshes share. The others in it are being drawn, so the Lock would
    // wait for the render thread, which at such a moment is busy with everything else that is new. Instead the buffer gets a
    // copy of ours at once, not after three such waits: the game reads and writes there, and the bytes go into the queue.
    // The copy must hold what the buffer holds. Nothing, if nobody ever wrote to it; else it is read, without a wait unless
    // bytes for it are still in the queue: then this Lock goes the usual way.
    bool CopyShared(void* buffer)
    {
        BufferDesc d;
        if (m_stateBlock || m_dead || !FindDesc(buffer, &d) || d.Pool() != D3DPOOL_MANAGED || (d.Usage() & D3DUSAGE_DYNAMIC) || !d.Size() || d.Size() > kMaxStaged) return false;
        const UINT size = d.Size();
        if (!d.untouched && Busy(m_lastWrite.load(std::memory_order_relaxed)) && Busy(LastUse(buffer, false))) return false;
        uint32_t loads = 0;
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            if (HeldByLoader(buffer)) return false;
            loads = m_loaderLocks;
            while (m_sharedBytes + size > kMaxShared) {
                auto oldest = m_staging.end();
                for (auto it = m_staging.begin(); it != m_staging.end(); ++it)
                    if (it->second.shared && !it->second.locks && (oldest == m_staging.end() || m_sharedClock - it->second.used > m_sharedClock - oldest->second.used)) oldest = it;
                if (oldest == m_staging.end()) return false;
                Forget(oldest);  // the buffer has it all, or the queue
                ++m_avoided.dropped;
            }
        }
        std::unique_ptr<uint8_t[]> bytes(new (std::nothrow) uint8_t[size]);
        if (!bytes) return false;
        if (d.untouched) memset(bytes.get(), 0, size);
        else {
            void* held = nullptr;
            if (FAILED(Original<PFN_BufferLock>(buffer, kSlotLock)(buffer, 0, 0, &held, D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE))) return false;
            memcpy(bytes.get(), held, size);
            Original<PFN_BufferUnlock>(buffer, kSlotUnlock)(buffer);
        }
        Touch(buffer);  // from here on
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        if (loads != m_loaderLocks) return false;  // a loader came while it was read: perhaps to this one
        Staging& s = m_staging[buffer];
        s.bytes  = std::move(bytes);
        s.size   = size;
        s.shared = true;
        m_sharedBytes += size;
        m_hasStaging = true;
        ++m_avoided.copied;
        return true;
    }

    // A buffer, perhaps one the queue still draws with, is about to be overwritten: the game writes to memory of ours, and the bytes go into
    // the queue behind those draws, as with the staged ones. The draws see what they would have seen; nobody waits.
    bool StartWrite(void* buffer, UINT offset, UINT size, void** data, DWORD flags)
    {
        BufferDesc d;
        if (m_writing || !data || flags || !size || size > kMaxPayload || m_stateBlock || m_dead || !FindDesc(buffer, &d)) return false;
        if (d.Pool() == D3DPOOL_DEFAULT || (d.Usage() & D3DUSAGE_DYNAMIC) || offset > d.Size() || size > d.Size() - offset) return false;
        if (m_writeRoom < size) {
            m_writeRoom  = std::max<UINT>(size, 64u << 10);
            m_writeBytes.reset(new uint8_t[m_writeRoom]);
        }
        m_writingBy   = ThreadId();
        m_writing     = buffer;
        m_writeOffset = offset;
        m_writeSize   = size;
        *data = m_writeBytes.get();
        ++m_avoided.writes;
        Touch(buffer);
        return true;
    }
    HRESULT EndWrite()
    {
        void* const buffer = m_writing;
        const UINT offset = m_writeOffset, size = m_writeSize;
        m_writing = nullptr;
        if (!Recording() || m_stateBlock || m_dead) {
            WaitForQueue("Unlock of a buffer in use");
            return Upload(buffer, offset, size, 0, m_writeBytes.get());
        }
        static_cast<IUnknown*>(buffer)->AddRef();
        Record([buffer, offset, size](FrontDevice& f, const uint8_t* bytes) {
            const HRESULT hr = f.UploadManaged(buffer, offset, size, 0, bytes);
            static_cast<IUnknown*>(buffer)->Release();
            return hr;
        }, m_writeBytes.get(), size);
        MarkUse(buffer, m_write);  // whoever locks it next finds these bytes there
        m_lastWrite.store(m_write, std::memory_order_release);
        return D3D_OK;
    }
    // Any thread: until the reader is behind `until`. A loader may hold a lock of the game's while it waits here. Should the
    // reader ever need the thread that wants that lock, neither would move again: so this ends when nothing moves for long.
    void WaitBehind(uint32_t until)
    {
        const auto behind = [&] {
            const uint32_t tail = m_tail.load(std::memory_order_acquire);  // before the head: the tail never passes it
            return Pending(until, tail, m_head.load(std::memory_order_acquire)) != 0;
        };
        if (!behind()) return;
        Wake();
        uint32_t seen = m_tail.load(std::memory_order_acquire);
        ULONGLONG moved = GetTickCount64();
        while (behind() && WaitForSingleObject(m_thread, 1) == WAIT_TIMEOUT) {
            Wake();
            const uint32_t tail = m_tail.load(std::memory_order_acquire);
            const ULONGLONG now = GetTickCount64();
            if (tail != seen) { seen = tail; moved = now; }
            else if (now - moved > kGiveUpMs) {
                BDX_ERROR("Render thread: stands still for %llu ms, thread %lu no longer waits for it", now - moved, ThreadId());
                TellStuck();
                return;
            }
        }
    }
    // A loader thread locks a buffer. Whatever the game's thread had written to one before must be in it.
    void WaitForWrites() { WaitBehind(m_lastWrite.load(std::memory_order_acquire)); }
    // The recording thread, or one that was it when it locked something and is not any more.
    void WaitForQueue(const char* why)
    {
        if (Recording()) Drain(why);
        else WaitBehind(m_head.load(std::memory_order_acquire));
    }
    // For the hang log: called while the threads stand still or fight, so it only looks. No lock is waited for.
    static int TellState(void* self, char* out, size_t room)
    {
        FrontDevice& f = *static_cast<FrontDevice*>(self);
        const uint32_t tail = f.m_tail.load(std::memory_order_acquire), head = f.m_head.load(std::memory_order_acquire);
        const void* run = tail != head ? reinterpret_cast<const void*>(reinterpret_cast<const Node*>(f.m_ring + (tail & (kRing - 1)))->run) : nullptr;
        const auto look = [](std::mutex& m) { if (!m.try_lock()) return "held"; m.unlock(); return "free"; };
        const char* staging = look(f.m_stagingMutex);
        const char* descs   = look(f.m_descMutex);
        return _snprintf_s(out, room, _TRUNCATE, "presents=%u owner=%lu render=%lu tail=%08x head=%08x command=%p sleeping=%d armed=%d wait_for=%08x last_write=%08x writing=%p by=%lu staging=%s descs=%s present_result=%08lx",
                           f.m_presents.load(), f.m_owner.load(), f.m_workerId, tail, head, run, f.m_sleeping.load(), f.m_armed.load(), f.m_waitFor.load(),
                           f.m_lastWrite.load(), f.m_writing.load(), f.m_writingBy.load(), staging, descs, static_cast<unsigned long>(f.m_presentResult.load()));
    }
    // Which command the reader is in: an address for d3d9.map.
    void TellStuck()
    {
        const uint32_t tail = m_tail.load(std::memory_order_acquire), head = m_head.load(std::memory_order_acquire);
        const void* run = tail != head ? reinterpret_cast<const void*>(reinterpret_cast<const Node*>(m_ring + (tail & (kRing - 1)))->run) : nullptr;
        BDX_ERROR("Render thread: frame %u, position %08x of %08x, in command %p (d3d9.dll at %p)", m_presents.load(std::memory_order_relaxed), tail, head, run, static_cast<const void*>(&__ImageBase));
    }

    HRESULT LockBuffer(void* buffer, UINT offset, UINT size, void** data, DWORD flags, bool overwrites, bool meshFill)
    {
        const auto real = Original<PFN_BufferLock>(buffer, kSlotLock);
        if (!Recording()) {
            LoaderLocks(buffer);
            if (m_avoid & (kAvoidWrites | kAvoidStops)) WaitForWrites();
            if (!(flags & D3DLOCK_READONLY)) Touch(buffer);
            const HRESULT hr = real(buffer, offset, size, data, flags);
            if (FAILED(hr)) {
                std::lock_guard<std::mutex> lock(m_stagingMutex);
                DropHeld(buffer, ThreadId());
            }
            return hr;
        }
        HRESULT staged = D3D_OK;
        if (m_hasStaging && LockCopy(buffer, offset, size, data, flags, &staged)) return staged;
        if (meshFill && (m_avoid & kAvoidStops) && !(flags & D3DLOCK_READONLY))
            if (CopyShared(buffer) && LockCopy(buffer, offset, size, data, flags, &staged)) return staged;
        if (!(flags & D3DLOCK_READONLY)) Touch(buffer);
        // In use or not: the Lock itself waits for the runtime's lock too.
        if (overwrites && (m_avoid & kAvoidWrites) && StartWrite(buffer, offset, size, data, flags)) return D3D_OK;
        // These two may look at a buffer that is drawn with, but not at one whose bytes are still in the queue.
        if ((flags & (D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE)) && !Busy(m_lastWrite.load(std::memory_order_relaxed))) return real(buffer, offset, size, data, flags);

        const uint32_t use = LastUse(buffer, false);
        if (!Busy(use)) return real(buffer, offset, size, data, flags);
        const long long start = Now();
        WaitFor(use);
        m_syncTicks += Now() - start;
        ++m_lockWaits;
        Count("Lock of a buffer in use");
        // Written again and again while it is drawn: from the third time on it gets a copy. First the copy must hold what the
        // buffer holds.
        uint32_t loads = 0;
        bool conflicted = true;
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            const int conflicts = ++m_staging[buffer].conflicts;
            m_hasStaging = true;
            loads = m_loaderLocks;
            if (conflicts < 3 || HeldByLoader(buffer)) conflicted = false;
        }
        if (!conflicted) return real(buffer, offset, size, data, flags);
        D3DINDEXBUFFER_DESC ib = {};
        D3DVERTEXBUFFER_DESC vb = {};
        const D3DRESOURCETYPE type = static_cast<IDirect3DResource9*>(buffer)->GetType();
        const HRESULT desc = type == D3DRTYPE_VERTEXBUFFER ? static_cast<IDirect3DVertexBuffer9*>(buffer)->GetDesc(&vb) : static_cast<IDirect3DIndexBuffer9*>(buffer)->GetDesc(&ib);
        const UINT whole = type == D3DRTYPE_VERTEXBUFFER ? vb.Size : ib.Size;
        const D3DPOOL pool = type == D3DRTYPE_VERTEXBUFFER ? vb.Pool : ib.Pool;
        void* held = nullptr;
        if (FAILED(desc) || !whole || whole > kMaxStaged || pool == D3DPOOL_DEFAULT || FAILED(real(buffer, 0, 0, &held, D3DLOCK_READONLY)))
            return real(buffer, offset, size, data, flags);
        std::unique_ptr<uint8_t[]> bytes = std::make_unique<uint8_t[]>(whole), sent;
        memcpy(bytes.get(), held, whole);
        if (m_skipSame && type == D3DRTYPE_INDEXBUFFER && pool == D3DPOOL_MANAGED && !(ib.Usage & D3DUSAGE_DYNAMIC) && whole <= kMaxSent) {
            sent.reset(new (std::nothrow) uint8_t[whole]);
            if (sent) memcpy(sent.get(), held, whole);
        }
        Original<PFN_BufferUnlock>(buffer, kSlotUnlock)(buffer);
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            if (loads == m_loaderLocks) {  // else a loader came while it was read
                Staging& s  = m_staging[buffer];
                s.bytes     = std::move(bytes);
                s.size      = whole;
                s.conflicts = std::max(s.conflicts, 3);
                if (sent) {
                    MakeSentRoom(whole);
                    m_sentBytes += whole;
                    s.sent = std::move(sent);
                }
            }
        }
        return LockCopy(buffer, offset, size, data, flags, &staged) ? staged : real(buffer, offset, size, data, flags);
    }

    // True: the buffer has a copy, and *hr is what locking that one said. A loader may throw a copy away as long as nobody
    // has it locked, so finding and locking are one step.
    bool LockCopy(void* buffer, UINT offset, UINT size, void** data, DWORD flags, HRESULT* hr)
    {
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        const auto it = m_staging.find(buffer);
        if (it == m_staging.end() || !it->second.bytes) return false;
        if (it->second.locks && it->second.holder != ThreadId()) {  // the thread that drew before this one has it
            it->second.outdated = true;
            return false;
        }
        *hr = LockStaging(it->second, offset, size, data, flags);
        return true;
    }

    HRESULT LockStaging(Staging& s, UINT offset, UINT size, void** data, DWORD flags)
    {
        if (!data || offset > s.size) return D3DERR_INVALIDCALL;
        const UINT count = size ? size : s.size - offset;
        if (count > s.size - offset) return D3DERR_INVALIDCALL;
        if (s.locks++ == 0) {
            s.holder = ThreadId();
            s.offset = offset;
            s.count  = count;
            s.flags  = flags;
        } else {  // a second lock before the first ends: send all of both
            const UINT end = std::max(s.offset + s.count, offset + count);
            s.offset = std::min(s.offset, offset);
            s.count  = end - s.offset;
            s.flags &= flags;
        }
        *data = s.bytes.get() + offset;
        s.used = ++m_sharedClock;
        ++m_stagedLocks;
        return D3D_OK;
    }

    HRESULT UnlockBuffer(void* buffer)
    {
        const auto real = Original<PFN_BufferUnlock>(buffer, kSlotUnlock);
        // Who locked it decides, not who draws now: between the two another thread may have begun to draw.
        const DWORD self = ThreadId();
        if (m_writing == buffer && m_writingBy == self) return EndWrite();
        Staging* s = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            if (DropHeld(buffer, self)) return real(buffer);
            const auto it = m_staging.find(buffer);
            if (it != m_staging.end() && it->second.bytes && it->second.locks && it->second.holder == self) s = &it->second;
        }
        if (!s) return real(buffer);
        // Locked, so it stays where it is.
        const HRESULT hr = s->locks > 1 || (s->flags & D3DLOCK_READONLY) || !s->count || HoldsAlready(*s) ? D3D_OK : SendStaged(buffer, *s);
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        const auto it = m_staging.find(buffer);
        if (it != m_staging.end() && it->second.locks && !--it->second.locks && it->second.outdated) Forget(it);
        return hr;
    }

    void MakeSentRoom(UINT size)  // under m_stagingMutex. A buffer without `sent` is written each time, as before.
    {
        while (m_sentBytes + size > kMaxSent) {
            Staging* oldest = nullptr;
            for (auto& [buffer, s] : m_staging)
                if (s.sent && !s.locks && (!oldest || m_sharedClock - s.used > m_sharedClock - oldest->used)) oldest = &s;
            if (!oldest) return;
            m_sentBytes -= oldest->size;
            oldest->sent.reset();
        }
    }
    // The game fills some index buffers again and again with what is in them: its particles' quads are 0 1 2 2 1 3 4 5 6 ..
    // each time. A draw under way uses the buffer, so each such write stopped the runtime's worker until that had done all it
    // was given, to put the same bytes there. A write that changes nothing is left out; any other goes the way it did.
    bool HoldsAlready(Staging& s)
    {
        if (!s.sent) return false;
        bool keep = !s.flags && !m_dead && !m_stateBlock && Recording() && !m_uploadFailed.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            if (s.outdated) keep = false;  // a loader thread wrote to the buffer itself
            if (!keep) {
                m_sentBytes -= s.size;
                s.sent.reset();
            }
        }
        if (!keep) return false;
        if (!memcmp(s.sent.get() + s.offset, s.bytes.get() + s.offset, s.count)) {
            ++m_same.skipped;
            m_same.skippedBytes += s.count;
            return true;
        }
        memcpy(s.sent.get() + s.offset, s.bytes.get() + s.offset, s.count);
        ++m_same.changed;
        return false;
    }

    // The render thread's, or the game's with the queue empty: a write to a buffer that has `sent`.
    HRESULT UploadKnown(void* buffer, UINT offset, UINT size, DWORD flags, const void* data)
    {
        const long long start = Now();
        const HRESULT hr = Upload(buffer, offset, size, flags, data);
        const long long took = Now() - start;
        m_knownTicks.fetch_add(took, std::memory_order_relaxed);
        if (took > m_knownLongest.load(std::memory_order_relaxed)) m_knownLongest.store(took, std::memory_order_relaxed);
        // Then no `sent` is to be trusted any more: from here on everything is written, as before.
        if (FAILED(hr) && !m_uploadFailed.exchange(true)) BDX_WARN("Render thread: an index buffer could not be written (%s): writes that change nothing are sent again", HResultName(hr));
        return hr;
    }

    HRESULT SendStaged(void* buffer, const Staging& copy)
    {
        const Staging* s = &copy;
        const UINT offset = s->offset, count = s->count;
        const DWORD flags = s->flags;
        const uint8_t* from = s->bytes.get() + offset;
        m_stagedBytes += count;
        if (count > kMaxPayload || m_dead || m_stateBlock || !Recording()) {
            WaitForQueue("Unlock of a large buffer");
            return s->sent ? UploadKnown(buffer, offset, count, flags, from) : Upload(buffer, offset, count, flags, from);
        }
        static_cast<IUnknown*>(buffer)->AddRef();
        const bool managed = s->shared, copied = managed || s->conflicts >= 3, known = s->sent != nullptr;
        const HRESULT hr = Record([buffer, offset, count, flags, managed, known](FrontDevice& f, const uint8_t* bytes) {
            const HRESULT done = managed ? f.UploadManaged(buffer, offset, count, flags, bytes) : known ? f.UploadKnown(buffer, offset, count, flags, bytes) : Upload(buffer, offset, count, flags, bytes);
            static_cast<IUnknown*>(buffer)->Release();
            return done;
        }, from, count);
        // As in EndWrite: the copy may be gone by the next Lock (thrown away, or a loader came), the bytes still in the queue.
        if (copied && (m_avoid & (kAvoidWrites | kAvoidStops))) {
            MarkUse(buffer, m_write);
            m_lastWrite.store(m_write, std::memory_order_release);
        }
        return hr;
    }

    // ------------------------------------------------------------------------------------------------ hooks
    static HRESULT STDMETHODCALLTYPE HookBufferLock(void* b, UINT offset, UINT size, void** data, DWORD flags)
    {
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        if (!f || f->OnWorker() || FromRuntime(_ReturnAddress())) {
            // The ray tracing reads each new mesh. Bytes that are only read need no stop of the worker either.
            BufferDesc d;
            if (f && flags == D3DLOCK_READONLY && (f->m_avoid & kAvoidStops) && !FromRuntime(_ReturnAddress()) && f->FindDesc(b, &d) && d.Pool() == D3DPOOL_MANAGED) flags |= D3DLOCK_NOOVERWRITE;
            return Original<PFN_BufferLock>(b, kSlotLock)(b, offset, size, data, flags);
        }
        void* const caller = _ReturnAddress();
        f->TellLocking(b);
        spike::Scope timed(spike::Kind::Lock);
        const HRESULT hr = f->LockBuffer(b, offset, size, data, flags, FromIndexFill(caller), FromMeshFill(caller));
        if (FAILED(hr)) f->m_preload.Unlocked(b);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookBufferUnlock(void* b)
    {
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        if (!f || f->OnWorker() || FromRuntime(_ReturnAddress())) return Original<PFN_BufferUnlock>(b, kSlotUnlock)(b);
        spike::Scope timed(spike::Kind::Unlock);
        const HRESULT hr = f->UnlockBuffer(b);
        f->m_preload.Unlocked(b);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookLockRect(void* t, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags)
    {
        FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire);
        if (f) {
            f->WaitForUse(t, true, "LockRect of a texture in use");
            f->WaitForCopies(static_cast<IDirect3DBaseTexture9*>(t), "LockRect of a texture just copied");
            f->TellLocking(t);
        }
        spike::Scope timed(spike::Kind::Lock);
        const HRESULT hr = Original<PFN_LockRect>(t, kSlotLockTexture)(t, level, lr, r, flags);
        if (f && FAILED(hr)) f->m_preload.Unlocked(t);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookLockFace(void* t, D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags)
    {
        FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire);
        if (f) {
            f->WaitForUse(t, true, "LockRect of a cube map in use");
            f->WaitForCopies(static_cast<IDirect3DBaseTexture9*>(t), "LockRect of a cube map just copied");
            f->m_preload.Locking(t);
        }
        spike::Scope timed(spike::Kind::Lock);
        const HRESULT hr = Original<PFN_LockFace>(t, kSlotLockTexture)(t, face, level, lr, r, flags);
        if (f && FAILED(hr)) f->m_preload.Unlocked(t);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookLockBox(void* t, UINT level, D3DLOCKED_BOX* lb, const D3DBOX* b, DWORD flags)
    {
        FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire);
        if (f) {
            f->WaitForUse(t, true, "LockBox of a volume in use");
            f->m_preload.Locking(t);
        }
        spike::Scope timed(spike::Kind::Lock);
        const HRESULT hr = Original<PFN_LockBox>(t, kSlotLockTexture)(t, level, lb, b, flags);
        if (f && FAILED(hr)) f->m_preload.Unlocked(t);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookUnlockTexture(void* t, UINT level)
    {
        spike::Scope timed(spike::Kind::Unlock);
        const HRESULT hr = Original<PFN_UnlockRect>(t, kSlotUnlockTexture)(t, level);
        if (FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire)) f->m_preload.Unlocked(t);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookUnlockFace(void* t, D3DCUBEMAP_FACES face, UINT level)
    {
        spike::Scope timed(spike::Kind::Unlock);
        const HRESULT hr = Original<PFN_UnlockFace>(t, kSlotUnlockTexture)(t, face, level);
        if (FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire)) f->m_preload.Unlocked(t);
        return hr;
    }
    // The wait for a copy under way, if there is one.
    void TellLocking(void* resource)
    {
        spike::Scope timed(spike::Kind::Queue);
        m_preload.Locking(resource);
    }
    // A level of a texture is locked: the queue knows the texture.
    void PreloadSurface(void* surface, bool locking)
    {
        if (!m_preload.On()) return;
        IDirect3DBaseTexture9* texture = nullptr;
        if (FAILED(static_cast<IDirect3DSurface9*>(surface)->GetContainer(__uuidof(IDirect3DBaseTexture9), reinterpret_cast<void**>(&texture))) || !texture) return;
        if (locking) m_preload.Locking(texture);
        else m_preload.Unlocked(texture);
        texture->Release();
    }
    static HRESULT STDMETHODCALLTYPE HookUnlockSurface(void* s)
    {
        spike::Scope timed(spike::Kind::Unlock);
        const HRESULT hr = Original<PFN_UnlockSurface>(s, kSlotUnlockSurface)(s);
        if (FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire)) f->PreloadSurface(s, false);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookSurfaceReleaseDC(void* s, HDC dc)
    {
        const HRESULT hr = Original<PFN_ReleaseDC>(s, kSlotReleaseDC)(s, dc);
        if (FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire)) f->PreloadSurface(s, false);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookLockSurface(void* s, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags)
    {
        FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire);
        if (f) {
            f->WaitForSurface(static_cast<IDirect3DSurface9*>(s), "LockRect of a surface in use");
            f->PreloadSurface(s, true);
        }
        spike::Scope timed(spike::Kind::Lock);
        const HRESULT hr = Original<PFN_LockSurface>(s, kSlotLockSurface)(s, lr, r, flags);
        if (f && FAILED(hr)) f->PreloadSurface(s, false);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE HookSurfaceDC(void* s, HDC* dc)
    {
        FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire);
        if (f) {
            f->WaitForSurface(static_cast<IDirect3DSurface9*>(s), "GetDC of a surface in use");
            f->PreloadSurface(s, true);
        }
        const HRESULT hr = Original<PFN_GetDC>(s, kSlotGetDC)(s, dc);
        if (f && FAILED(hr)) f->PreloadSurface(s, false);
        return hr;
    }
    // The effect lets go of the texture it held. The reference goes with the queue: given back a little later, in its order,
    // by the thread that owns the lock anyway.
    static ULONG STDMETHODCALLTYPE HookTextureRelease(void* t)
    {
        const auto real = Original<PFN_Release>(t, kSlotRelease);
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        if (!f || !FromEffectTexture(_ReturnAddress()) || !f->Recording() || f->m_stateBlock || f->m_dead) return real(t);
        f->Record([t, real](FrontDevice&, const uint8_t*) {
            if (!real(t)) gputrace::Add(gputrace::Count::Released);
            return D3D_OK;
        });
        ++f->m_avoided.releases;
        return 1;
    }
    static HRESULT STDMETHODCALLTYPE HookBufferDesc(void* b, void* out)
    {
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        BufferDesc d;
        // Only the game: it cannot hold a buffer that was not made here. An extension's own may have an address we remember.
        if (!f || !out || !FromGame(_ReturnAddress()) || !f->Recording() || f->m_presentResult.load() != D3D_OK || !f->FindDesc(b, &d))
            return Original<PFN_GetDesc>(b, kSlotGetDesc)(b, out);
        if (d.indices) memcpy(out, &d.index, sizeof(d.index));
        else memcpy(out, &d.vertex, sizeof(d.vertex));
        ++f->m_avoided.descs;
        return D3D_OK;
    }
    // With the switch off the slot is left as it was: its neighbour is named twice.
    SlotHook ReleaseHook() const { return m_avoid & kAvoidReleases ? SlotHook{kSlotRelease, Fn(&HookTextureRelease)} : SlotHook{kSlotGetDevice, Fn(&HookGetDevice)}; }
    SlotHook DescHook() const { return m_avoid & kAvoidDescs ? SlotHook{kSlotGetDesc, Fn(&HookBufferDesc)} : SlotHook{kSlotGetDevice, Fn(&HookGetDevice)}; }

    // D3DX asks a resource for its device and then draws or copies with it: that must be recorded too.
    static HRESULT STDMETHODCALLTYPE HookGetDevice(void* object, IDirect3DDevice9** pp)
    {
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        if (!f || !pp || !f->Recording() || FromRuntime(_ReturnAddress())) return Original<PFN_GetDevice>(object, kSlotGetDevice)(object, pp);
        f->AddRef();
        *pp = f;
        return D3D_OK;
    }
    static HRESULT STDMETHODCALLTYPE HookIssue(void* q, DWORD flags)
    {
        const auto real = Original<PFN_QueryIssue>(q, kSlotIssue);
        FrontDevice* f = g_front.load(std::memory_order_acquire);
        if (!f || FromRuntime(_ReturnAddress()) || !f->Recording() || f->Direct()) return real(q, flags);
        static_cast<IUnknown*>(q)->AddRef();
        f->Record([q, flags, real](FrontDevice&, const uint8_t*) {
            const HRESULT hr = real(q, flags);
            static_cast<IUnknown*>(q)->Release();
            return hr;
        });
        f->MarkUse(q, f->m_write);
        return S_OK;
    }
    static HRESULT STDMETHODCALLTYPE HookGetData(void* q, void* data, DWORD size, DWORD flags)
    {
        if (FrontDevice* f = FromRuntime(_ReturnAddress()) ? nullptr : g_front.load(std::memory_order_acquire)) f->WaitForUse(q, true, "GetData of a query just issued");
        const HRESULT hr = Original<PFN_QueryData>(q, kSlotGetData)(q, data, size, flags);
        if (hr != S_FALSE || (flags & D3DGETDATA_FLUSH) || !splice::Installed()) return hr;
        // A caller that sits in a loop without asking for a flush used to be served by the unwrapping of the frame. One that
        // looks once per frame is served by the next Present, and must not be made to wait here.
        static std::atomic<uint64_t> frame{0};
        static std::atomic<uint32_t> misses{0};
        const uint64_t now = ExtensionManager::Get().GetFrameIndex();
        if (frame.exchange(now) != now) misses = 0;
        if (++misses % 64) return hr;
        return Original<PFN_QueryData>(q, kSlotGetData)(q, data, size, flags | D3DGETDATA_FLUSH);
    }

    template <typename F>
    static void* Fn(F f) { return reinterpret_cast<void*>(f); }

    void Hooked(bool ok)
    {
        if (ok || m_serial) return;
        m_serial = true;
        BDX_ERROR("Render thread: the locks of a resource could not be watched - every call now waits for the device");
    }
    HRESULT NewBuffer(HRESULT hr, IDirect3DResource9* buffer, UINT size, DWORD usage, D3DPOOL pool)
    {
        if (FAILED(hr) || !buffer) return hr;
        Hooked(HookTable(buffer, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotLock, Fn(&HookBufferLock)}, {kSlotUnlock, Fn(&HookBufferUnlock)}, DescHook()}));
        NoteDesc(buffer);
        Track(buffer, size, (usage & D3DUSAGE_DYNAMIC) != 0 && pool == D3DPOOL_DEFAULT);
        if (pool == D3DPOOL_MANAGED) m_preload.Add(static_cast<IDirect3DResource9*>(buffer));
        return hr;
    }
    void NewSurface(IDirect3DSurface9* surface)
    {
        Hooked(HookTable(surface, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotLockSurface, Fn(&HookLockSurface)}, {kSlotGetDC, Fn(&HookSurfaceDC)}, {kSlotUnlockSurface, Fn(&HookUnlockSurface)}, {kSlotReleaseDC, Fn(&HookSurfaceReleaseDC)}}));
    }
    HRESULT NewSurface(HRESULT hr, IDirect3DSurface9** pp)
    {
        if (SUCCEEDED(hr) && pp && *pp) NewSurface(*pp);
        return hr;
    }

    // ------------------------------------------------------------------------------------------------ what is bound
    template <typename T>
    static void Hold(T*& held, T* now)  // render thread; the recorder added the reference
    {
        T* const before = held;
        held = now;
        if (before) before->Release();
    }
    void Retire(const void* object)  // no longer bound: needed until the last draw recorded
    {
        if (object && Busy(m_lastDraw)) MarkUse(object, m_lastDraw);
    }
    // The next call of each kind must reach the device even if it repeats the last.
    void ForgetValues() { ++m_values; }
    void ForgetSent()
    {
        ForgetValues();
        m_texturesKnown = 0;
        for (Stream& s : m_streams) s.known = false;
        m_indicesKnown = m_vsKnown = m_psKnown = m_declKnown = false;
    }
    // A state block was applied: anything may be bound.
    void ForgetBindings()
    {
        for (const void* t : m_textures) Retire(t);
        for (const Stream& s : m_streams) Retire(s.buffer);
        Retire(m_indices);
        for (auto& t : m_textures) t = nullptr;
        for (Stream& s : m_streams) s = Stream{};
        m_indices = nullptr;
        ForgetSent();
        m_texturesForeign = 0xFFFF;
        m_buffersForeign  = kForeignIndices | 0xF;
    }
    // The ring is empty and the device holds nothing: created or reset.
    void ForgetAll()
    {
        for (auto& t : m_textures) t = nullptr;
        for (Stream& s : m_streams) s = Stream{};
        m_indices = nullptr;
        ForgetSent();
        m_texturesForeign = m_buffersForeign = 0;
        m_depthKnown = false;
        for (bool& k : m_targetKnown) k = false;
    }
    void ReleaseHeld()  // the ring is empty
    {
        for (auto*& t : m_heldTextures) Hold<IDirect3DBaseTexture9>(t, nullptr);
        for (auto*& s : m_heldStreams) Hold<IDirect3DVertexBuffer9>(s, nullptr);
        for (auto*& s : m_heldTargets) Hold<IDirect3DSurface9>(s, nullptr);
        Hold<IDirect3DSurface9>(m_heldDepth, nullptr);
        Hold<IDirect3DIndexBuffer9>(m_heldIndices, nullptr);
        Hold<IDirect3DVertexDeclaration9>(m_heldDecl, nullptr);
        Hold<IDirect3DVertexShader9>(m_heldVs, nullptr);
        Hold<IDirect3DPixelShader9>(m_heldPs, nullptr);
    }

    // ------------------------------------------------------------------------------------------------ measurements
    static long long Now()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }
    void Count(const char* why)
    {
        for (Reason& r : m_reasons) {
            if (r.why && r.why != why) continue;
            r.why = why;
            ++r.count;
            return;
        }
    }
    void FrameReport(long long waitTicks)
    {
        const long long now = Now();
        const double toMs = 1000.0 / static_cast<double>(m_frequency.QuadPart);
        if (m_csv && m_lastPresentEnd) {
            const double frame = (now - m_lastPresentEnd) * toMs, wait = waitTicks * toMs, sync = m_syncTicks * toMs, pace = m_paceTicks * toMs;
            ULONG64 cycles = 0;  // few of them in a long game_ms: the game's thread was waiting or had no processor
            QueryThreadCycleTime(GetCurrentThread(), &cycles);
            const long long busy = m_deviceBusy.load(), period = m_devicePeriod.load();
            fprintf(m_csv, "%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%u,%u,%u,%u,%u,%u,%.4f,%.3f,%.4f,%lld\n", m_presents.load(), frame, frame - wait - sync - pace, wait, sync, busy * toMs, period * toMs,
                    m_commands, m_draws, m_ringBytes >> 10, m_syncs, m_lockWaits, m_stagedLocks, m_stagedBytes >> 10,
                    pace, m_gameCycles ? static_cast<double>(cycles - m_gameCycles) * 1e-6 : 0.0, m_deviceIdle.load() * toMs, now);
            m_gameCycles = cycles;
            if (m_presents % 60 == 0) fflush(m_csv);
        }
        m_lastPresentEnd = now;
        m_syncTicks = 0;
        m_commands = m_draws = m_ringBytes = m_syncs = m_lockWaits = m_stagedLocks = m_stagedBytes = 0;
        if (m_presents % 1200 != 0) return;
        std::string line;
        for (const Reason& r : m_reasons) {
            if (!r.why) break;
            const char* name = strrchr(r.why, ':');
            char item[128];
            snprintf(item, sizeof(item), "%s%s x%u", line.empty() ? "" : ", ", name ? name + 1 : r.why, r.count);
            line += item;
        }
        if (m_avoid) BDX_INFO("Render thread: kept out of the lock so far: %u releases, %u copies, %u descriptions, %u writes", m_avoided.releases, m_avoided.copies, m_avoided.descs, m_avoided.writes);
        if (m_avoid & kAvoidStops) BDX_INFO("Render thread: shared mesh buffers: %u copied, %u copies dropped, %u KB held; writes so far without a stop of the runtime's worker %u, with one %u", m_avoided.copied, m_avoided.dropped, m_sharedBytes >> 10, m_stopsAvoided.load(), m_stopsMade.load());
        if (m_skipSame)
            BDX_INFO("Render thread: index buffers written again so far: %u times with the same bytes, left out (%llu KB); %u times with others, %.1f ms on the render thread, longest %.2f ms; %u KB held",
                     m_same.skipped, m_same.skippedBytes >> 10, m_same.changed, m_knownTicks.load() * toMs, m_knownLongest.load() * toMs, m_sentBytes >> 10);
        if (m_preload.On()) {
            const PreloadQueue::Totals t = m_preload.Read();
            BDX_INFO("Render thread: loaded ahead so far: %u resources, %u not drawn before, %.1f ms, longest %.2f ms; %u gone before their turn, %u waiting", t.loaded, t.worked, t.ms, t.maxMs, t.gone, t.waiting);
        }
        BDX_INFO("Render thread: %u frames; waits so far: %s; failed calls %u, changes of the drawing thread %u", m_presents.load(), line.empty() ? "none" : line.c_str(), m_failures.load(), m_ownerChanges);
    }

    // ------------------------------------------------------------------------------------------------ IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DDevice9)) {
            *ppv = static_cast<IDirect3DDevice9*>(this);
            AddRef();
            return S_OK;
        }
        Drain("QueryInterface");
        return m_px->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_refs)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG r = InterlockedDecrement(&m_refs);
        if (r == 0) {
            Drain("Release");
            m_stop.store(true, std::memory_order_release);
            Wake();
            WaitForSingleObject(m_thread, 5000);
            hang::SetSource(nullptr, nullptr);
            g_front.store(nullptr, std::memory_order_release);
            m_preload.TurnOff();
            ReleaseHeld();
            m_px->Release();
            delete this;
        }
        return static_cast<ULONG>(r);
    }

    // ------------------------------------------------------------------------------------------------ frame
    // What the last finished Present said. Asking the device each frame would empty the ring each frame.
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override
    {
        if (removed::Holding()) return D3DERR_DEVICELOST;
        if (m_presentResult.load() == D3D_OK) return D3D_OK;
        Drain("TestCooperativeLevel");
        const HRESULT hr = m_px->TestCooperativeLevel();
        m_presentResult = hr;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pp) override
    {
        if (removed::Holding()) return D3DERR_DEVICELOST;  // what the game holds stays valid
        Direct();
        Drain("Reset");
        ReleaseHeld();
        {
            std::lock_guard<std::mutex> lock(m_stagingMutex);
            m_staging.clear();
            m_sharedBytes = m_sentBytes = 0;
        }
        ForgetAll();
        m_preload.Pause();
        const HRESULT hr = m_px->Reset(pp);
        m_preload.Resume();
        m_presentResult = hr;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) override
    {
        if (removed::Holding()) {
            Sleep(5);  // nothing else slows the game down now
            return D3DERR_DEVICELOST;
        }
        if (Direct()) return m_px->Present(src, dst, wnd, dirty);
        if (m_presents == 0) {
            pace::RaiseProcess();
            limiter::Install();
            inlineworld::Install();
            stallwatch::Start();
            spike::Start(m_workerId);
        }
        pace::Join(pace::Role::Game);
        const long long start = Now();
        if (dirty) {
            Drain("Present of a region");
            ExtensionManager::Get().DispatchGameFrame();
            return m_px->Present(src, dst, wnd, dirty);
        }
        // The frame before this one must be done: its lights are in the buffer the game is about to fill again.
        if (Busy(m_lastPresent)) WaitFor(m_lastPresent);
        long long waited = Now() - start;
        ExtensionManager::Get().DispatchGameFrame();
        struct { RECT src, dst; bool hasSrc, hasDst; } r = {src ? *src : RECT{}, dst ? *dst : RECT{}, src != nullptr, dst != nullptr};
        Record([r, wnd](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->Present(r.hasSrc ? &r.src : nullptr, r.hasDst ? &r.dst : nullptr, wnd, nullptr);
            f.m_presentResult = hr;
            const long long now = Now();
            if (queuetrace::On()) queuetrace::Frame(ExtensionManager::Get().GetFrameIndex(), Presenter::Get().Shows(), f.m_idleTicks, f.m_owner);
            if (f.m_deviceMark) {
                f.m_devicePeriod = now - f.m_deviceMark;
                f.m_deviceBusy   = now - f.m_deviceMark - f.m_idleTicks;
                f.m_deviceIdle   = f.m_idleTicks;
            }
            f.m_deviceMark = now;
            f.m_idleTicks  = 0;
            f.m_preload.NextFrame();
            return D3D_OK;  // the game asks through m_presentResult
        });
        m_lastPresent = m_write;
        ForgetSent();  // as the proxy does: the menu and the post-processing use the device directly
        ++m_presents;
        hang::Alive(m_presents);
        if (ExtensionManager::Get().Synchronous()) {
            const long long again = Now();
            WaitFor(m_write);
            waited += Now() - again;
        } else {
            Wake();
        }
        m_paceTicks = pace::Hold();
        FrameReport(waited);
        spike::Frame(m_presents);
        return m_presentResult;
    }
    HRESULT STDMETHODCALLTYPE BeginScene() override
    {
        if (Direct()) return m_px->BeginScene();
        return Record([](FrontDevice& f, const uint8_t*) { return f.m_px->BeginScene(); });
    }
    HRESULT STDMETHODCALLTYPE EndScene() override
    {
        if (Direct()) return m_px->EndScene();
        Record([](FrontDevice& f, const uint8_t*) { return f.m_px->EndScene(); });
        Wake();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) override
    {
        if (Direct()) return m_px->Clear(count, rects, flags, color, z, stencil);
        if (!rects) count = 0;
        Record([=](FrontDevice& f, const uint8_t* data) {
            return f.m_px->Clear(count, count ? reinterpret_cast<const D3DRECT*>(data) : nullptr, flags, color, z, stencil);
        }, rects, count * sizeof(D3DRECT));
        Wake();
        return D3D_OK;
    }

    // ------------------------------------------------------------------------------------------------ draws
    void Drawn()
    {
        m_lastDraw = m_write;
        ++m_draws;
        Wake();
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT count) override
    {
        if (Direct()) return m_px->DrawPrimitive(t, start, count);
        Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->DrawPrimitive(t, start, count); });
        Drawn();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT minVertex, UINT vertices, UINT start, UINT count) override
    {
        if (Direct()) return m_px->DrawIndexedPrimitive(t, base, minVertex, vertices, start, count);
        Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->DrawIndexedPrimitive(t, base, minVertex, vertices, start, count); });
        Drawn();
        return D3D_OK;
    }
    void StreamGone()  // the runtime unbinds stream 0 after a draw from memory
    {
        Retire(m_streams[0].buffer);
        m_streams[0] = Stream{};
        m_streams[0].known = true;
        m_buffersForeign &= ~1u;
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT count, const void* data, UINT stride) override
    {
        const uint64_t bytes = static_cast<uint64_t>(VerticesOf(t, count)) * stride;
        if (Direct()) return m_px->DrawPrimitiveUP(t, count, data, stride);
        if (!data || !bytes || bytes > kMaxPayload) {
            Drain("DrawPrimitiveUP");
            StreamGone();
            Hold<IDirect3DVertexBuffer9>(m_heldStreams[0], nullptr);
            return m_px->DrawPrimitiveUP(t, count, data, stride);
        }
        Record([=](FrontDevice& f, const uint8_t* vertices) {
            const HRESULT hr = f.m_px->DrawPrimitiveUP(t, count, vertices, stride);
            Hold<IDirect3DVertexBuffer9>(f.m_heldStreams[0], nullptr);
            return hr;
        }, data, static_cast<uint32_t>(bytes));
        Drawn();
        StreamGone();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT minVertex, UINT vertices, UINT count, const void* indices, D3DFORMAT format, const void* data, UINT stride) override
    {
        const uint64_t bytes      = (static_cast<uint64_t>(minVertex) + vertices) * stride;
        const uint64_t indexBytes = static_cast<uint64_t>(VerticesOf(t, count)) * (format == D3DFMT_INDEX32 ? 4 : 2);
        if (Direct()) return m_px->DrawIndexedPrimitiveUP(t, minVertex, vertices, count, indices, format, data, stride);
        if (!data || !indices || !bytes || !indexBytes || bytes + indexBytes > kMaxPayload) {
            Drain("DrawIndexedPrimitiveUP");
            StreamGone();
            Retire(m_indices);
            m_indices = nullptr;
            m_indicesKnown = true;
            Hold<IDirect3DVertexBuffer9>(m_heldStreams[0], nullptr);
            Hold<IDirect3DIndexBuffer9>(m_heldIndices, nullptr);
            return m_px->DrawIndexedPrimitiveUP(t, minVertex, vertices, count, indices, format, data, stride);
        }
        const uint32_t padded = (static_cast<uint32_t>(indexBytes) + 3u) & ~3u;  // the vertices follow, aligned
        uint8_t* scratch = nullptr;
        if (padded != indexBytes) {  // two bytes past the game's array are not ours to read
            m_scratch.resize(padded);
            scratch = m_scratch.data();
            memcpy(scratch, indices, static_cast<size_t>(indexBytes));
        }
        Record([=](FrontDevice& f, const uint8_t* payload) {
            const HRESULT hr = f.m_px->DrawIndexedPrimitiveUP(t, minVertex, vertices, count, payload, format, payload + padded, stride);
            Hold<IDirect3DVertexBuffer9>(f.m_heldStreams[0], nullptr);
            Hold<IDirect3DIndexBuffer9>(f.m_heldIndices, nullptr);
            return hr;
        }, scratch ? scratch : indices, padded, data, static_cast<uint32_t>(bytes));
        Drawn();
        StreamGone();
        Retire(m_indices);
        m_indices = nullptr;
        m_indicesKnown = true;
        return D3D_OK;
    }

    // ------------------------------------------------------------------------------------------------ bindings
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, IDirect3DBaseTexture9* t) override
    {
        if (Direct()) return m_px->SetTexture(stage, t);
        if (stage >= kTextures) { Drain("SetTexture of a vertex stage"); return m_px->SetTexture(stage, t); }
        const uint32_t bit = 1u << stage;
        if ((m_texturesKnown & bit) && m_textures[stage] == t) return D3D_OK;
        if (m_textures[stage] != t) Retire(m_textures[stage]);
        m_textures[stage] = t;
        m_texturesKnown |= bit;
        m_texturesForeign &= ~bit;
        AddRefTo(t);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetTexture(stage, t);
            Hold(f.m_heldTextures[stage], t);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT n, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) override
    {
        if (Direct() || n >= kStreams) { Drain("SetStreamSource"); return m_px->SetStreamSource(n, vb, offset, stride); }
        Stream& s = m_streams[n];
        if (s.known && s.buffer == vb && s.offset == offset && s.stride == stride) return D3D_OK;
        if (s.buffer != vb) Retire(s.buffer);
        s = Stream{vb, offset, stride, true};
        m_buffersForeign &= ~(1u << n);
        AddRefTo(vb);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetStreamSource(n, vb, offset, stride);
            Hold(f.m_heldStreams[n], vb);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* ib) override
    {
        if (Direct()) return m_px->SetIndices(ib);
        if (m_indicesKnown && m_indices == ib) return D3D_OK;
        if (m_indices != ib) Retire(m_indices);
        m_indices = ib;
        m_indicesKnown = true;
        m_buffersForeign &= ~kForeignIndices;
        AddRefTo(ib);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetIndices(ib);
            Hold(f.m_heldIndices, ib);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* d) override
    {
        if (Direct()) return m_px->SetVertexDeclaration(d);
        if (m_declKnown && m_decl == d) return D3D_OK;
        m_decl = d;
        m_declKnown = true;
        AddRefTo(d);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetVertexDeclaration(d);
            Hold(f.m_heldDecl, d);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override
    {
        if (Direct()) return m_px->SetFVF(fvf);
        m_declKnown = false;
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->SetFVF(fvf); });
    }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* s) override
    {
        if (Direct()) return m_px->SetVertexShader(s);
        if (m_vsKnown && m_vs == s) return D3D_OK;
        m_vs = s;
        m_vsKnown = true;
        AddRefTo(s);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetVertexShader(s);
            Hold(f.m_heldVs, s);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* s) override
    {
        if (Direct()) return m_px->SetPixelShader(s);
        if (m_psKnown && m_ps == s) return D3D_OK;
        m_ps = s;
        m_psKnown = true;
        AddRefTo(s);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetPixelShader(s);
            Hold(f.m_heldPs, s);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9* rt) override
    {
        if (Direct() || i >= 4) { Drain("SetRenderTarget"); return m_px->SetRenderTarget(i, rt); }
        m_targets[i]     = rt;
        m_targetKnown[i] = true;
        if (i == 0) m_viewportKnown = 0;  // the runtime sets it to the whole target
        AddRefTo(rt);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetRenderTarget(i, rt);
            Hold(f.m_heldTargets[i], rt);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9** pp) override
    {
        if (!Direct() && i < 4 && pp && m_targetKnown[i]) {
            *pp = m_targets[i];
            AddRefTo(*pp);
            return *pp ? D3D_OK : D3DERR_NOTFOUND;
        }
        Drain("GetRenderTarget");
        const HRESULT hr = m_px->GetRenderTarget(i, pp);
        if (SUCCEEDED(hr) && i < 4) {
            m_targets[i]     = *pp;
            m_targetKnown[i] = true;
            AddRefTo(*pp);
            Hold(m_heldTargets[i], *pp);
            if (*pp) NewSurface(*pp);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* ds) override
    {
        if (Direct()) return m_px->SetDepthStencilSurface(ds);
        m_depth      = ds;
        m_depthKnown = true;
        AddRefTo(ds);
        return Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->SetDepthStencilSurface(ds);
            Hold(f.m_heldDepth, ds);
            return hr;
        });
    }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** pp) override
    {
        if (!Direct() && pp && m_depthKnown) {
            *pp = m_depth;
            AddRefTo(*pp);
            return *pp ? D3D_OK : D3DERR_NOTFOUND;
        }
        Drain("GetDepthStencilSurface");
        const HRESULT hr = m_px->GetDepthStencilSurface(pp);
        if (SUCCEEDED(hr)) {
            m_depth      = *pp;
            m_depthKnown = true;
            AddRefTo(*pp);
            Hold(m_heldDepth, *pp);
        }
        return hr;
    }

    // ------------------------------------------------------------------------------------------------ values
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override
    {
        if (Direct()) return m_px->SetRenderState(s, v);
        const UINT i = static_cast<UINT>(s);
        const bool command = s == D3DRS_POINTSIZE || s == D3DRS_ADAPTIVETESS_X || s == D3DRS_ADAPTIVETESS_Y;
        if (i < 256 && !command) {
            if (m_renderKnown[i] == m_values && m_render[i] == v) return D3D_OK;
            m_render[i]      = v;
            m_renderKnown[i] = m_values;
        }
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->SetRenderState(s, v); });
    }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override
    {
        if (Direct()) return m_px->SetSamplerState(s, t, v);
        const UINT i = static_cast<UINT>(t);
        if (s < 16 && i < 14) {
            if (m_samplerKnown[s][i] == m_values && m_samplerValue[s][i] == v) return D3D_OK;
            m_samplerValue[s][i] = v;
            m_samplerKnown[s][i] = m_values;
        }
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->SetSamplerState(s, t, v); });
    }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v) override
    {
        if (Direct()) return m_px->SetTextureStageState(s, t, v);
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->SetTextureStageState(s, t, v); });
    }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) override
    {
        if (Direct() || !m) { Drain("SetTransform"); return m_px->SetTransform(s, m); }
        return Record([=](FrontDevice& f, const uint8_t* data) { return f.m_px->SetTransform(s, reinterpret_cast<const D3DMATRIX*>(data)); }, m, sizeof(*m));
    }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) override
    {
        if (Direct() || !m) { Drain("MultiplyTransform"); return m_px->MultiplyTransform(s, m); }
        return Record([=](FrontDevice& f, const uint8_t* data) { return f.m_px->MultiplyTransform(s, reinterpret_cast<const D3DMATRIX*>(data)); }, m, sizeof(*m));
    }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* v) override
    {
        if (Direct() || !v) { Drain("SetViewport"); return m_px->SetViewport(v); }
        if (m_viewportKnown == m_values && memcmp(&m_viewport, v, sizeof(*v)) == 0) return D3D_OK;
        m_viewport      = *v;
        m_viewportKnown = m_values;
        return Record([](FrontDevice& f, const uint8_t* data) { return f.m_px->SetViewport(reinterpret_cast<const D3DVIEWPORT9*>(data)); }, v, sizeof(*v));
    }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override
    {
        if (Direct() || !r) { Drain("SetScissorRect"); return m_px->SetScissorRect(r); }
        return Record([](FrontDevice& f, const uint8_t* data) { return f.m_px->SetScissorRect(reinterpret_cast<const RECT*>(data)); }, r, sizeof(*r));
    }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* m) override
    {
        if (Direct() || !m) { Drain("SetMaterial"); return m_px->SetMaterial(m); }
        return Record([](FrontDevice& f, const uint8_t* data) { return f.m_px->SetMaterial(reinterpret_cast<const D3DMATERIAL9*>(data)); }, m, sizeof(*m));
    }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD i, const D3DLIGHT9* l) override
    {
        if (Direct() || !l) { Drain("SetLight"); return m_px->SetLight(i, l); }
        return Record([=](FrontDevice& f, const uint8_t* data) { return f.m_px->SetLight(i, reinterpret_cast<const D3DLIGHT9*>(data)); }, l, sizeof(*l));
    }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD i, BOOL e) override
    {
        if (Direct()) return m_px->LightEnable(i, e);
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->LightEnable(i, e); });
    }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD i, const float* p) override
    {
        if (Direct() || !p) { Drain("SetClipPlane"); return m_px->SetClipPlane(i, p); }
        return Record([=](FrontDevice& f, const uint8_t* data) { return f.m_px->SetClipPlane(i, reinterpret_cast<const float*>(data)); }, p, 4 * sizeof(float));
    }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT n, UINT s) override
    {
        if (Direct()) return m_px->SetStreamSourceFreq(n, s);
        return Record([=](FrontDevice& f, const uint8_t*) { return f.m_px->SetStreamSourceFreq(n, s); });
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT start, const float* data, UINT count) override
    {
        if (Direct() || !data || !count || start >= 256 || count > 256 - start) { Drain("SetVertexShaderConstantF"); return m_px->SetVertexShaderConstantF(start, data, count); }
        TrimKnownConstants(m_vsConst, m_vsConstKnown, m_values, &start, &data, &count);
        if (!count) return D3D_OK;
        memcpy(&m_vsConst[start * 4], data, count * 16);
        for (UINT i = start; i < start + count; ++i) m_vsConstKnown[i] = m_values;
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetVertexShaderConstantF(start, reinterpret_cast<const float*>(p), count); }, data, count * 16);
    }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT start, const float* data, UINT count) override
    {
        if (Direct() || !data || !count || start >= 224 || count > 224 - start) { Drain("SetPixelShaderConstantF"); return m_px->SetPixelShaderConstantF(start, data, count); }
        TrimKnownConstants(m_psConst, m_psConstKnown, m_values, &start, &data, &count);
        if (!count) return D3D_OK;
        memcpy(&m_psConst[start * 4], data, count * 16);
        for (UINT i = start; i < start + count; ++i) m_psConstKnown[i] = m_values;
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetPixelShaderConstantF(start, reinterpret_cast<const float*>(p), count); }, data, count * 16);
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT s, const int* d, UINT c) override
    {
        if (Direct() || !d || c > 16) { Drain("SetVertexShaderConstantI"); return m_px->SetVertexShaderConstantI(s, d, c); }
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetVertexShaderConstantI(s, reinterpret_cast<const int*>(p), c); }, d, c * 16);
    }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT s, const int* d, UINT c) override
    {
        if (Direct() || !d || c > 16) { Drain("SetPixelShaderConstantI"); return m_px->SetPixelShaderConstantI(s, d, c); }
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetPixelShaderConstantI(s, reinterpret_cast<const int*>(p), c); }, d, c * 16);
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT s, const BOOL* d, UINT c) override
    {
        if (Direct() || !d || c > 16) { Drain("SetVertexShaderConstantB"); return m_px->SetVertexShaderConstantB(s, d, c); }
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetVertexShaderConstantB(s, reinterpret_cast<const BOOL*>(p), c); }, d, c * 4);
    }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT s, const BOOL* d, UINT c) override
    {
        if (Direct() || !d || c > 16) { Drain("SetPixelShaderConstantB"); return m_px->SetPixelShaderConstantB(s, d, c); }
        return Record([=](FrontDevice& f, const uint8_t* p) { return f.m_px->SetPixelShaderConstantB(s, reinterpret_cast<const BOOL*>(p), c); }, d, c * 4);
    }

    // ------------------------------------------------------------------------------------------------ copies
    // A thread that only loads makes these on the device at once, as without a render thread.
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* s, IDirect3DBaseTexture9* d) override
    {
        if (!Recording() || Direct() || !s || !d) return m_px->UpdateTexture(s, d);
        s->AddRef();
        d->AddRef();
        Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->UpdateTexture(s, d);
            s->Release();
            d->Release();
            return hr;
        });
        MarkUse(s, m_write);
        MarkUse(d, m_write);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* s, const RECT* r, IDirect3DSurface9* d, const POINT* at) override
    {
        if (!Recording() || Direct() || !s || !d) return m_px->UpdateSurface(s, r, d, at);
        s->AddRef();
        d->AddRef();
        const RECT  rect = r ? *r : RECT{};
        const POINT point = at ? *at : POINT{};
        const bool  hasRect = r != nullptr, hasPoint = at != nullptr;
        Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->UpdateSurface(s, hasRect ? &rect : nullptr, d, hasPoint ? &point : nullptr);
            s->Release();
            d->Release();
            return hr;
        });
        MarkSurface(s, m_write);
        MarkSurface(d, m_write);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d, const RECT* dr, D3DTEXTUREFILTERTYPE filter) override
    {
        if (!Recording() || Direct() || !s || !d) return m_px->StretchRect(s, sr, d, dr, filter);
        s->AddRef();
        d->AddRef();
        const RECT from = sr ? *sr : RECT{}, to = dr ? *dr : RECT{};
        const bool hasFrom = sr != nullptr, hasTo = dr != nullptr;
        Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->StretchRect(s, hasFrom ? &from : nullptr, d, hasTo ? &to : nullptr, filter);
            s->Release();
            d->Release();
            return hr;
        });
        MarkCopied(s);
        MarkCopied(d);
        Wake();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) override
    {
        if (!Recording() || Direct() || !s) return m_px->ColorFill(s, r, c);
        s->AddRef();
        const RECT rect = r ? *r : RECT{};
        const bool hasRect = r != nullptr;
        Record([=](FrontDevice& f, const uint8_t*) {
            const HRESULT hr = f.m_px->ColorFill(s, hasRect ? &rect : nullptr, c);
            s->Release();
            return hr;
        });
        MarkCopied(s);
        return D3D_OK;
    }

    // ------------------------------------------------------------------------------------------------ state blocks
    class Block final : public IDirect3DStateBlock9 {
    public:
        Block(IDirect3DStateBlock9* real, FrontDevice* front) : m_real(real), m_front(front) { m_front->AddRef(); }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (!ppv) return E_POINTER;
            if (riid != __uuidof(IUnknown) && riid != __uuidof(IDirect3DStateBlock9)) { *ppv = nullptr; return E_NOINTERFACE; }
            *ppv = static_cast<IDirect3DStateBlock9*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_refs)); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const LONG r = InterlockedDecrement(&m_refs);
            if (r == 0) {
                m_real->Release();
                m_front->Release();
                delete this;
            }
            return static_cast<ULONG>(r);
        }
        HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** pp) override
        {
            if (!pp) return D3DERR_INVALIDCALL;
            m_front->AddRef();
            *pp = m_front;
            return D3D_OK;
        }
        HRESULT STDMETHODCALLTYPE Capture() override
        {
            if (m_front->Direct()) return m_real->Capture();
            IDirect3DStateBlock9* const b = m_real;
            b->AddRef();
            return m_front->Record([b](FrontDevice&, const uint8_t*) {
                const HRESULT hr = b->Capture();
                b->Release();
                return hr;
            });
        }
        HRESULT STDMETHODCALLTYPE Apply() override
        {
            if (m_front->Direct()) return m_real->Apply();
            IDirect3DStateBlock9* const b = m_real;
            b->AddRef();
            m_front->ForgetBindings();
            return m_front->Record([b](FrontDevice&, const uint8_t*) {
                const HRESULT hr = b->Apply();
                b->Release();
                return hr;
            });
        }
    private:
        IDirect3DStateBlock9* m_real;
        FrontDevice*          m_front;
        volatile LONG         m_refs = 1;
    };
    HRESULT Wrap(HRESULT hr, IDirect3DStateBlock9** pp)
    {
        if (SUCCEEDED(hr) && pp && *pp) *pp = new Block(*pp, this);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** pp) override { Direct(); Drain("CreateStateBlock"); return Wrap(m_px->CreateStateBlock(t, pp), pp); }
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override
    {
        Direct();
        Drain("BeginStateBlock");
        const HRESULT hr = m_px->BeginStateBlock();
        m_stateBlock = SUCCEEDED(hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** pp) override
    {
        Direct();
        Drain("EndStateBlock");
        m_stateBlock = false;
        return Wrap(m_px->EndStateBlock(pp), pp);
    }

    // ------------------------------------------------------------------------------------------------ creation: any thread, at once
    template <typename F>
    static HRESULT Timed(F create)
    {
        spike::Scope timed(spike::Kind::Create);
        gputrace::Add(gputrace::Count::Created);
        return create();
    }
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DTexture9** pp, HANDLE* sh) override
    {
        const HRESULT hr = Timed([&] { return m_px->CreateTexture(w, h, l, u, f, p, pp, sh); });
        if (FAILED(hr) || !pp || !*pp) return hr;
        Hooked(HookTable(*pp, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotLockTexture, Fn(&HookLockRect)}, {kSlotUnlockTexture, Fn(&HookUnlockTexture)}, ReleaseHook()}));
        if (p == D3DPOOL_MANAGED) m_preload.Add(*pp);
        ComPtr<IDirect3DSurface9> level;
        if (FirstOfKind(0, u, p) && SUCCEEDED((*pp)->GetSurfaceLevel(0, &level))) NewSurface(level.Get());
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT e, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DCubeTexture9** pp, HANDLE* sh) override
    {
        const HRESULT hr = Timed([&] { return m_px->CreateCubeTexture(e, l, u, f, p, pp, sh); });
        if (FAILED(hr) || !pp || !*pp) return hr;
        Hooked(HookTable(*pp, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotLockTexture, Fn(&HookLockFace)}, {kSlotUnlockTexture, Fn(&HookUnlockFace)}, ReleaseHook()}));
        if (p == D3DPOOL_MANAGED) m_preload.Add(*pp);
        ComPtr<IDirect3DSurface9> level;
        if (FirstOfKind(1, u, p) && SUCCEEDED((*pp)->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_X, 0, &level))) NewSurface(level.Get());
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT w, UINT h, UINT d, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DVolumeTexture9** pp, HANDLE* sh) override
    {
        const HRESULT hr = Timed([&] { return m_px->CreateVolumeTexture(w, h, d, l, u, f, p, pp, sh); });
        if (FAILED(hr) || !pp || !*pp) return hr;
        Hooked(HookTable(*pp, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotLockTexture, Fn(&HookLockBox)}, {kSlotUnlockTexture, Fn(&HookUnlockTexture)}, ReleaseHook()}));
        if (p == D3DPOOL_MANAGED) m_preload.Add(*pp);
        return hr;
    }
    // The surfaces of a texture may have a vtable of their own for each pool and usage.
    bool FirstOfKind(uint32_t type, DWORD usage, D3DPOOL pool)
    {
        const uint32_t kind = type | (static_cast<uint32_t>(pool) << 1) | (usage << 4);
        std::lock_guard<std::mutex> lock(m_stagingMutex);
        if (std::find(m_kinds.begin(), m_kinds.end(), kind) != m_kinds.end()) return false;
        m_kinds.push_back(kind);
        return true;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD u, DWORD fvf, D3DPOOL p, IDirect3DVertexBuffer9** pp, HANDLE* sh) override { const HRESULT hr = Timed([&] { return m_px->CreateVertexBuffer(len, u, fvf, p, pp, sh); }); return NewBuffer(hr, pp ? *pp : nullptr, len, u, p); }
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DIndexBuffer9** pp, HANDLE* sh) override { const HRESULT hr = Timed([&] { return m_px->CreateIndexBuffer(len, u, f, p, pp, sh); }); return NewBuffer(hr, pp ? *pp : nullptr, len, u, p); }
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lock, IDirect3DSurface9** pp, HANDLE* sh) override { return NewSurface(m_px->CreateRenderTarget(w, h, f, ms, q, lock, pp, sh), pp); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL disc, IDirect3DSurface9** pp, HANDLE* sh) override { return NewSurface(m_px->CreateDepthStencilSurface(w, h, f, ms, q, disc, pp, sh), pp); }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT f, D3DPOOL p, IDirect3DSurface9** pp, HANDLE* sh) override { return NewSurface(m_px->CreateOffscreenPlainSurface(w, h, f, p, pp, sh), pp); }
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** pp) override { return m_px->CreateVertexDeclaration(e, pp); }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** pp) override
    {
        const HRESULT hr = m_px->CreateQuery(t, pp);
        if (SUCCEEDED(hr) && pp && *pp) Hooked(HookTable(*pp, {{kSlotGetDevice, Fn(&HookGetDevice)}, {kSlotIssue, Fn(&HookIssue)}, {kSlotGetData, Fn(&HookGetData)}}));
        return hr;
    }
    // The extensions look at new shaders with the tables their OnDraw uses.
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* fn, IDirect3DVertexShader9** pp) override { if (Recording()) Drain("CreateVertexShader"); return m_px->CreateVertexShader(fn, pp); }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* fn, IDirect3DPixelShader9** pp) override { if (Recording()) Drain("CreatePixelShader"); return m_px->CreatePixelShader(fn, pp); }

    // ------------------------------------------------------------------------------------------------ answers that never change
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** pp) override { return m_px->GetDirect3D(pp); }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* p) override { return m_px->GetDeviceCaps(p); }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT sc, D3DDISPLAYMODE* p) override { return m_px->GetDisplayMode(sc, p); }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) override { return m_px->GetCreationParameters(p); }
    UINT    STDMETHODCALLTYPE GetAvailableTextureMem() override { return m_px->GetAvailableTextureMem(); }
    UINT    STDMETHODCALLTYPE GetNumberOfSwapChains() override { return m_px->GetNumberOfSwapChains(); }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT sc, D3DRASTER_STATUS* p) override { return m_px->GetRasterStatus(sc, p); }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT sc, UINT bb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** pp) override { return NewSurface(m_px->GetBackBuffer(sc, bb, t, pp), pp); }
    void    STDMETHODCALLTYPE SetCursorPosition(int x, int y, DWORD f) override { m_px->SetCursorPosition(x, y, f); }
    BOOL    STDMETHODCALLTYPE ShowCursor(BOOL b) override { return m_px->ShowCursor(b); }

    // ------------------------------------------------------------------------------------------------ everything else waits for the device
#define BDX_WAIT(call) do { Direct(); Drain(__FUNCTION__); return m_px->call; } while (0)
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { BDX_WAIT(EvictManagedResources()); }
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT x, UINT y, IDirect3DSurface9* s) override { BDX_WAIT(SetCursorProperties(x, y, s)); }
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pp, IDirect3DSwapChain9** sc) override { BDX_WAIT(CreateAdditionalSwapChain(pp, sc)); }
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT i, IDirect3DSwapChain9** sc) override { BDX_WAIT(GetSwapChain(i, sc)); }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL b) override { BDX_WAIT(SetDialogBoxMode(b)); }
    void    STDMETHODCALLTYPE SetGammaRamp(UINT sc, DWORD f, const D3DGAMMARAMP* r) override { Direct(); Drain("SetGammaRamp"); m_px->SetGammaRamp(sc, f, r); }
    void    STDMETHODCALLTYPE GetGammaRamp(UINT sc, D3DGAMMARAMP* r) override { Direct(); Drain("GetGammaRamp"); m_px->GetGammaRamp(sc, r); }
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* d) override { BDX_WAIT(GetRenderTargetData(rt, d)); }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT sc, IDirect3DSurface9* d) override { BDX_WAIT(GetFrontBufferData(sc, d)); }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) override { BDX_WAIT(GetTransform(s, m)); }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* v) override { BDX_WAIT(GetViewport(v)); }
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* m) override { BDX_WAIT(GetMaterial(m)); }
    HRESULT STDMETHODCALLTYPE GetLight(DWORD i, D3DLIGHT9* l) override { BDX_WAIT(GetLight(i, l)); }
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD i, BOOL* e) override { BDX_WAIT(GetLightEnable(i, e)); }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD i, float* p) override { BDX_WAIT(GetClipPlane(i, p)); }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) override { BDX_WAIT(GetRenderState(s, v)); }
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* c) override { BDX_WAIT(SetClipStatus(c)); }
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* c) override { BDX_WAIT(GetClipStatus(c)); }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD s, IDirect3DBaseTexture9** pp) override { BDX_WAIT(GetTexture(s, pp)); }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD* v) override { BDX_WAIT(GetTextureStageState(s, t, v)); }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) override { BDX_WAIT(GetSamplerState(s, t, v)); }
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* n) override { BDX_WAIT(ValidateDevice(n)); }
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT n, const PALETTEENTRY* e) override { BDX_WAIT(SetPaletteEntries(n, e)); }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT n, PALETTEENTRY* e) override { BDX_WAIT(GetPaletteEntries(n, e)); }
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT n) override { BDX_WAIT(SetCurrentTexturePalette(n)); }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* n) override { BDX_WAIT(GetCurrentTexturePalette(n)); }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override { BDX_WAIT(GetScissorRect(r)); }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL b) override { BDX_WAIT(SetSoftwareVertexProcessing(b)); }
    BOOL    STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { BDX_WAIT(GetSoftwareVertexProcessing()); }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float n) override { BDX_WAIT(SetNPatchMode(n)); }
    float   STDMETHODCALLTYPE GetNPatchMode() override { BDX_WAIT(GetNPatchMode()); }
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT s, UINT d, UINT c, IDirect3DVertexBuffer9* b, IDirect3DVertexDeclaration9* decl, DWORD f) override { BDX_WAIT(ProcessVertices(s, d, c, b, decl, f)); }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** pp) override { BDX_WAIT(GetVertexDeclaration(pp)); }
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* f) override { BDX_WAIT(GetFVF(f)); }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** pp) override { BDX_WAIT(GetVertexShader(pp)); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT s, float* d, UINT c) override { BDX_WAIT(GetVertexShaderConstantF(s, d, c)); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT s, int* d, UINT c) override { BDX_WAIT(GetVertexShaderConstantI(s, d, c)); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT s, BOOL* d, UINT c) override { BDX_WAIT(GetVertexShaderConstantB(s, d, c)); }
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT n, IDirect3DVertexBuffer9** pp, UINT* o, UINT* s) override { BDX_WAIT(GetStreamSource(n, pp, o, s)); }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT n, UINT* s) override { BDX_WAIT(GetStreamSourceFreq(n, s)); }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** pp) override { BDX_WAIT(GetIndices(pp)); }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** pp) override { BDX_WAIT(GetPixelShader(pp)); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT s, float* d, UINT c) override { BDX_WAIT(GetPixelShaderConstantF(s, d, c)); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT s, int* d, UINT c) override { BDX_WAIT(GetPixelShaderConstantI(s, d, c)); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT s, BOOL* d, UINT c) override { BDX_WAIT(GetPixelShaderConstantB(s, d, c)); }
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT h, const float* s, const D3DRECTPATCH_INFO* i) override { BDX_WAIT(DrawRectPatch(h, s, i)); }
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT h, const float* s, const D3DTRIPATCH_INFO* i) override { BDX_WAIT(DrawTriPatch(h, s, i)); }
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT h) override { BDX_WAIT(DeletePatch(h)); }
#undef BDX_WAIT

    Device9Proxy* m_px;

private:
    ~FrontDevice()
    {
        if (m_thread) CloseHandle(m_thread);
        if (m_work) CloseHandle(m_work);
        if (m_done) CloseHandle(m_done);
        if (m_ring) VirtualFree(m_ring, 0, MEM_RELEASE);
        if (m_csv) fclose(m_csv);
    }

    static constexpr UINT kMaxStaged = 4u << 20;
    struct Stream { IDirect3DVertexBuffer9* buffer = nullptr; UINT offset = 0, stride = 0; bool known = false; };
    struct Reason { const char* why = nullptr; uint32_t count = 0; };

    volatile LONG      m_refs = 1;
    std::atomic<DWORD> m_owner;
    DWORD              m_workerId = 0;
    uint32_t           m_ownerChanges = 0;
    HANDLE             m_thread = nullptr, m_work = nullptr, m_done = nullptr;
    uint8_t*           m_ring = nullptr;
    std::atomic<bool>  m_stop{false};
    std::atomic<bool>  m_dead{false};
    std::atomic<bool>  m_serial{false};
    bool               m_stateBlock = false;

    // Positions in the ring count bytes and wrap around at 4 GB.
    alignas(64) std::atomic<uint32_t> m_head{kStart};
    std::atomic<bool>                 m_sleeping{false};
    alignas(64) std::atomic<uint32_t> m_tail{kStart};
    alignas(64) std::atomic<bool>     m_armed{false};
    std::atomic<uint32_t>             m_waitFor{0};

    // The recording thread's.
    alignas(64) uint32_t m_write = kStart;
    uint32_t             m_lastDraw = kStart, m_lastPresent = kStart;
    uint32_t             m_lastUse[65536] = {};
    uint32_t             m_values = 1;  // a stamp equal to it: the device will hold that value
    DWORD                m_render[256] = {};
    uint32_t             m_renderKnown[256] = {};
    DWORD                m_samplerValue[16][14] = {};
    uint32_t             m_samplerKnown[16][14] = {};
    float                m_vsConst[256 * 4] = {}, m_psConst[224 * 4] = {};
    uint32_t             m_vsConstKnown[256] = {}, m_psConstKnown[224] = {};
    D3DVIEWPORT9         m_viewport = {};
    uint32_t             m_viewportKnown = 0;
    IDirect3DBaseTexture9*       m_textures[kTextures] = {};
    uint32_t                     m_texturesKnown = 0;
    // One bit for each slot where a state block may have bound something nobody told us of.
    static constexpr uint32_t    kForeignIndices = 1u << 16;
    uint32_t                     m_texturesForeign = 0, m_buffersForeign = 0;
    Stream                       m_streams[kStreams];
    IDirect3DIndexBuffer9*       m_indices = nullptr;
    IDirect3DVertexDeclaration9* m_decl = nullptr;
    IDirect3DVertexShader9*      m_vs = nullptr;
    IDirect3DPixelShader9*       m_ps = nullptr;
    IDirect3DSurface9*           m_targets[4] = {};
    IDirect3DSurface9*           m_depth = nullptr;
    bool                         m_targetKnown[4] = {};
    bool                         m_indicesKnown = false, m_declKnown = false, m_vsKnown = false, m_psKnown = false, m_depthKnown = false;
    std::vector<uint8_t>         m_scratch;

    std::mutex                          m_stagingMutex;  // the map: its entries are the recording thread's
    std::unordered_map<void*, Staging>  m_staging;
    std::atomic<bool>                   m_hasStaging{false};
    std::vector<uint32_t>               m_kinds;

    // [Renderer] AvoidLock: the runtime has one lock for the whole device, and the render thread holds it while the driver
    // makes room for new textures. The game's thread then waited for it to hear things it already knew. 0: as before.
    static constexpr uint32_t kAvoidReleases = 1, kAvoidCopies = 2, kAvoidDescs = 4, kAvoidWrites = 8, kAvoidStops = 16, kAvoidAll = 31;
    static constexpr UINT     kMaxShared = 48u << 20;
    uint32_t                            m_avoid = 0;
    struct { uint32_t releases = 0, copies = 0, descs = 0, writes = 0, copied = 0, dropped = 0; } m_avoided;  // the recording thread's
    UINT                                m_sharedBytes = 0;  // under m_stagingMutex
    uint32_t                            m_sharedClock = 0;

    // [Renderer] SkipSameIndices, see HoldsAlready. 0: as before.
    static constexpr UINT               kMaxSent = 8u << 20;
    bool                                m_skipSame = false;
    UINT                                m_sentBytes = 0;  // under m_stagingMutex
    struct { uint32_t skipped = 0, changed = 0; unsigned long long skippedBytes = 0; } m_same;  // the recording thread's
    std::atomic<bool>                   m_uploadFailed{false};
    std::atomic<long long>              m_knownTicks{0}, m_knownLongest{0};
    std::atomic<uint32_t>               m_stopsAvoided{0}, m_stopsMade{0};
    uint32_t                            m_lastCopy = kStart;
    std::atomic<uint32_t>               m_lastWrite{kStart};
    std::atomic<void*>                  m_writing{nullptr};  // between StartWrite and EndWrite
    std::atomic<DWORD>                  m_writingBy{0};
    std::vector<Held>                   m_loaderHeld;        // under m_stagingMutex, as the next
    uint32_t                            m_loaderLocks = 0;
    UINT                                m_writeOffset = 0, m_writeSize = 0, m_writeRoom = 0;
    std::unique_ptr<uint8_t[]>          m_writeBytes;
    std::mutex                          m_descMutex;
    std::unordered_map<void*, BufferDesc> m_descs;
    static constexpr ULONGLONG          kPreloadRoom = 600ull << 20;
    PreloadQueue                        m_preload;
    uint32_t                            m_preloadSteps = 0;  // the render thread's

    // The render thread's: a reference for everything bound.
    alignas(64) IDirect3DBaseTexture9* m_heldTextures[kTextures] = {};
    IDirect3DVertexBuffer9*            m_heldStreams[kStreams] = {};
    IDirect3DIndexBuffer9*             m_heldIndices = nullptr;
    IDirect3DVertexDeclaration9*       m_heldDecl = nullptr;
    IDirect3DVertexShader9*            m_heldVs = nullptr;
    IDirect3DPixelShader9*             m_heldPs = nullptr;
    IDirect3DSurface9*                 m_heldTargets[4] = {};
    IDirect3DSurface9*                 m_heldDepth = nullptr;
    long long                          m_idleTicks = 0, m_deviceMark = 0;

    std::atomic<HRESULT>   m_presentResult{D3D_OK};
    std::atomic<uint32_t>  m_failures{0};
    std::atomic<long long> m_deviceBusy{0}, m_devicePeriod{0}, m_deviceIdle{0};

    LARGE_INTEGER m_frequency = {};
    FILE*         m_csv = nullptr;
    long long     m_lastPresentEnd = 0, m_syncTicks = 0, m_paceTicks = 0;
    ULONG64       m_gameCycles = 0;
    std::atomic<uint32_t> m_presents{0};  // the recording thread's; others may look
    uint32_t      m_commands = 0, m_draws = 0, m_ringBytes = 0, m_syncs = 0, m_lockWaits = 0, m_stagedLocks = 0, m_stagedBytes = 0;
    Reason        m_reasons[48];
};

}

IDirect3DDevice9* Device9Proxy::GameDevice(Device9Proxy* device, bool renderThread)
{
    if (!renderThread) return device;
    auto* front = new FrontDevice(device);
    if (!front->Start()) {
        BDX_ERROR("Render thread: could not be started - the game's thread drives the device");
        front->Discard();
        return device;
    }
    BDX_INFO("Render thread: on. The game's thread records, this one drives the device; at most one frame waits");
    return front;
}

IDirect3DDevice9* Device9Proxy::RecordingDevice() { return g_front.load(std::memory_order_acquire); }

void Device9Proxy::RunInOrder(void (*function)(void*), void* context)
{
    FrontDevice* f = g_front.load(std::memory_order_acquire);
    if (!f || !f->Recording() || f->Direct()) return function(context);
    f->Record([=](FrontDevice&, const uint8_t*) { function(context); return D3D_OK; });
}

}
