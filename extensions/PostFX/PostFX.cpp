// BullyDX12 PostFX extension: a complete example of a native D3D12 render pass injected into the
// game's frame (root signature, PSO, descriptor heaps, per-format pipeline cache, INI settings).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wrl/client.h>
#include <unordered_map>

#include "BullyDX12/BullyDX12.h"

#include "PostFX_VSMain.h"
#include "PostFX_PSMain.h"
#include "AntiAlias_Edges.h"
#include "AntiAlias_Weights.h"
#include "AntiAlias_Resolve.h"
#include "AreaTex.h"
#include "SearchTex.h"

using Microsoft::WRL::ComPtr;
using namespace bdx12;

namespace {

DXGI_FORMAT TypedFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:  return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:  return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:  return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:                             return f;
    }
}

struct Params {
    float invSize[2];
    float sharpen;
    float saturation;
    float vibrance;
    float contrast;
    float vignette;
    float gamma;
};
static_assert(sizeof(Params) == 32, "root constants layout");

enum class Pass { Original, Edges, Weights, Resolve };
constexpr DXGI_FORMAT kEdges = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kWeights = DXGI_FORMAT_R8G8B8A8_UNORM;

void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, D3D12_RESOURCE_STATES from,
                D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    cl->ResourceBarrier(1, &b);
}

HRESULT CreateTexture(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                      D3D12_RESOURCE_STATES initial, ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = fmt;
    if (initial == D3D12_RESOURCE_STATE_RENDER_TARGET)
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = fmt;
    return dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, initial,
        d.Flags ? &clear : nullptr, IID_PPV_ARGS(out));
}

// Both tables are uploaded once on the post-process queue, without a CPU wait.
struct Lookup {
    ComPtr<ID3D12Resource> texture, staging;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};

    HRESULT Prepare(ID3D12Device* dev, DXGI_FORMAT fmt, UINT w, UINT h, UINT pitch, const BYTE* data)
    {
        HRESULT hr = CreateTexture(dev, w, h, fmt, D3D12_RESOURCE_STATE_COPY_DEST, &texture);
        if (FAILED(hr)) return hr;
        auto desc = texture->GetDesc();
        UINT64 size;
        dev->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &size);
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buf = {};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = size;
        buf.DepthOrArraySize = buf.MipLevels = 1;
        buf.Height = buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging));
        if (FAILED(hr)) return hr;
        D3D12_RANGE noRead = {};
        void* dst;
        hr = staging->Map(0, &noRead, &dst);
        if (FAILED(hr)) return hr;
        for (UINT y = 0; y < h; ++y)
            memcpy(static_cast<BYTE*>(dst) + y * footprint.Footprint.RowPitch, data + y * pitch, pitch);
        staging->Unmap(0, nullptr);
        return S_OK;
    }

    void Upload(ID3D12GraphicsCommandList* cl)
    {
        D3D12_TEXTURE_COPY_LOCATION dest = {}, src = {};
        dest.pResource = texture.Get();
        dest.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = staging.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        cl->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
        Transition(cl, texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
};

class PostFX final : public IExtension {
public:
    const char* GetName() const override { return "PostFX"; }
    int         GetPriority() const override { return m_priority; }
    bool        WantsPostProcess() const override { return m_enabled; }

    bool OnInitialize(IHost* host) override
    {
        m_host     = host;
        m_enabled  = host->GetConfigInt("PostFX", "Enabled", 1) != 0;
        m_priority = host->GetConfigInt("PostFX", "Priority", 500);
        if (!m_enabled) return false;

        if (host->GetBackend() != Backend::D3D9On12) {
            host->Log(LogLevel::Warning, "PostFX: requires Backend=D3D9On12, disabled");
            return false;
        }
        m_params.sharpen    = host->GetConfigFloat("PostFX", "Sharpen", 0.35f);
        m_params.saturation = host->GetConfigFloat("PostFX", "Saturation", 1.05f);
        m_params.vibrance   = host->GetConfigFloat("PostFX", "Vibrance", 0.10f);
        m_params.contrast   = host->GetConfigFloat("PostFX", "Contrast", 1.03f);
        m_params.vignette   = host->GetConfigFloat("PostFX", "Vignette", 0.15f);
        m_params.gamma      = host->GetConfigFloat("PostFX", "Gamma", 1.0f);
        m_smaa              = host->GetConfigInt("PostFX", "SMAA", 0) != 0;
        return true;
    }

    void OnShutdown() override
    {
        m_psos.clear();
        m_edges.Reset();
        m_weights.Reset();
        m_area = {};
        m_search = {};
        m_rootSig.Reset();
        m_srvHeap.Reset();
        m_rtvHeap.Reset();
    }

    void OnPostProcess(const PostProcessContext& ctx) override
    {
        if (!EnsureBaseObjects()) return;
        const DXGI_FORMAT fmt = TypedFormat(ctx.format);
        ID3D12PipelineState* pso = GetPso(fmt);
        if (!pso) return;

        ID3D12Device* dev = m_host->GetD3D12Device();
        if (m_smaa) {
            ID3D12PipelineState* resolve = GetPso(fmt, Pass::Resolve);
            if (resolve && EnsureSmaa(ctx)) {
                pso = resolve;
            } else {
                m_host->Log(LogLevel::Warning, "PostFX: SMAA unavailable, using original PostFX");
                m_smaa = false;
            }
        }
        const UINT slot   = m_ring++ % kRing;

        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
        srvCpu.ptr += static_cast<SIZE_T>(slot) * m_srvInc * kViews;
        srvGpu.ptr += static_cast<UINT64>(slot) * m_srvInc * kViews;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(slot) * m_rtvInc;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format                          = TypedFormat(ctx.input->GetDesc().Format);
        srv.ViewDimension                   = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping         = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels             = 1;
        dev->CreateShaderResourceView(ctx.input, &srv, srvCpu);

        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format                        = fmt;
        rd.ViewDimension                 = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(ctx.output, &rd, rtv);

        Params p    = m_params;
        p.invSize[0] = 1.0f / static_cast<float>(ctx.width);
        p.invSize[1] = 1.0f / static_cast<float>(ctx.height);

        ID3D12GraphicsCommandList* cl = ctx.commandList;
        ID3D12DescriptorHeap* heaps[] = {m_srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(m_rootSig.Get());
        cl->SetGraphicsRoot32BitConstants(0, sizeof(Params) / 4, &p, 0);
        const D3D12_VIEWPORT vp = {0, 0, static_cast<float>(ctx.width), static_cast<float>(ctx.height), 0, 1};
        const D3D12_RECT     sc = {0, 0, static_cast<LONG>(ctx.width), static_cast<LONG>(ctx.height)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (m_smaa) DrawSmaa(cl, srvCpu, srvGpu, rtv);
        cl->SetGraphicsRootDescriptorTable(1, srvGpu);
        cl->SetPipelineState(pso);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->DrawInstanced(3, 1, 0, 0);
        if (m_smaa) {
            Transition(cl, m_edges.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Transition(cl, m_weights.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        if (ctx.drawn) *ctx.drawn = true;
    }

private:
    static constexpr UINT kRing = 256;
    // t0..t2 start at 0 for edges/resolve and 2 for weight calculation.
    static constexpr UINT kViews = 5; // scene, weights, edges, area, search

    bool EnsureSmaa(const PostProcessContext& ctx)
    {
        if (m_edges && ctx.width == m_width && ctx.height == m_height) return true;
        auto* dev = m_host->GetD3D12Device();
        if (!GetPso(kEdges, Pass::Edges) || !GetPso(kWeights, Pass::Weights)) return false;
        ComPtr<ID3D12Resource> edges, weights;
        const auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        HRESULT hr = CreateTexture(dev, ctx.width, ctx.height, kEdges, rt, &edges);
        if (SUCCEEDED(hr)) hr = CreateTexture(dev, ctx.width, ctx.height, kWeights, rt, &weights);
        if (SUCCEEDED(hr) && !m_area.texture) {
            hr = m_area.Prepare(dev, DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH, areaTexBytes);
            if (SUCCEEDED(hr)) hr = m_search.Prepare(dev, DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                                                     SEARCHTEX_PITCH, searchTexBytes);
            if (SUCCEEDED(hr)) {
                m_area.Upload(ctx.commandList);
                m_search.Upload(ctx.commandList);
            }
        }
        if (FAILED(hr)) {
            m_host->Log(LogLevel::Error, "PostFX: SMAA texture creation failed (0x%08lX)", hr);
            return false;
        }
        if (m_edges) {
            m_host->DeferredRelease(m_edges.Detach());
            m_host->DeferredRelease(m_weights.Detach());
        }
        m_edges = std::move(edges);
        m_weights = std::move(weights);
        m_width = ctx.width;
        m_height = ctx.height;
        m_host->Log(LogLevel::Info, "PostFX: SMAA 1x medium active at %ux%u", m_width, m_height);
        return true;
    }

    void DrawSmaa(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                  D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE rtv)
    {
        auto* dev = m_host->GetD3D12Device();
        for (auto* tex : {m_weights.Get(), m_edges.Get(), m_area.texture.Get(), m_search.texture.Get()}) {
            cpu.ptr += m_srvInc;
            dev->CreateShaderResourceView(tex, nullptr, cpu);
        }
        const auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        rtv.ptr += kRing * m_rtvInc;
        dev->CreateRenderTargetView(m_edges.Get(), nullptr, rtv);
        // SMAA's luma shader discards pixels without edges.
        const float clear[4] = {};
        cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->SetGraphicsRootDescriptorTable(1, gpu);
        cl->SetPipelineState(GetPso(kEdges, Pass::Edges));
        cl->DrawInstanced(3, 1, 0, 0);
        Transition(cl, m_edges.Get(), rt, ps);

        rtv.ptr += kRing * m_rtvInc;
        dev->CreateRenderTargetView(m_weights.Get(), nullptr, rtv);
        gpu.ptr += 2 * m_srvInc;
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->SetGraphicsRootDescriptorTable(1, gpu);
        cl->SetPipelineState(GetPso(kWeights, Pass::Weights));
        cl->DrawInstanced(3, 1, 0, 0);
        Transition(cl, m_weights.Get(), rt, ps);
    }

    bool EnsureBaseObjects()
    {
        if (m_rootSig) return true;
        if (m_broken) return false;
        ID3D12Device* dev = m_host->GetD3D12Device();
        if (!dev) return false;

        D3D12_DESCRIPTOR_RANGE range            = {};
        range.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors                    = m_smaa ? 3 : 1;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER params[2]                 = {};
        params[0].ParameterType                        = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues             = sizeof(Params) / 4;
        params[0].ShaderVisibility                     = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType                        = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges  = 1;
        params[1].DescriptorTable.pDescriptorRanges    = &range;
        params[1].ShaderVisibility                     = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rs = {};
        D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
        for (UINT i = 0; i < 2; ++i) {
            auto& s = samplers[i];
            s.Filter = i == 0 ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            s.ShaderRegister = i;
            s.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            s.MaxAnisotropy = 1;
        }
        rs.NumStaticSamplers = m_smaa ? 2 : 0;
        rs.pStaticSamplers = samplers;
        rs.NumParameters             = 2;
        rs.pParameters               = params;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                   D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                   D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                   D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        if (SUCCEEDED(hr))
            hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_rootSig));
        if (FAILED(hr)) {
            m_host->Log(LogLevel::Error, "PostFX: root signature failed: %s",
                        err ? static_cast<const char*>(err->GetBufferPointer()) : "");
            m_broken = true;
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors             = kRing * kViews;
        hd.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_srvHeap));
        if (SUCCEEDED(hr)) {
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = kRing * 3;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            hr       = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_rtvHeap));
        }
        if (FAILED(hr)) {
            m_host->Log(LogLevel::Error, "PostFX: descriptor heap creation failed (0x%08lX)", hr);
            m_rootSig.Reset();
            m_broken = true;
            return false;
        }
        m_srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        m_host->Log(LogLevel::Info, "PostFX: D3D12 pipeline ready");
        return true;
    }

    ID3D12PipelineState* GetPso(DXGI_FORMAT fmt, Pass pass = Pass::Original)
    {
        const UINT key = static_cast<UINT>(fmt) * 4 + static_cast<UINT>(pass);
        auto it = m_psos.find(key);
        if (it != m_psos.end()) return it->second.Get();

        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature                     = m_rootSig.Get();
        d.VS                                 = {g_PostFX_VSMain, sizeof(g_PostFX_VSMain)};
        switch (pass) {
        case Pass::Original: d.PS = {g_PostFX_PSMain, sizeof(g_PostFX_PSMain)}; break;
        case Pass::Edges:    d.PS = {g_SMAA_Edges, sizeof(g_SMAA_Edges)}; break;
        case Pass::Weights:  d.PS = {g_SMAA_Weights, sizeof(g_SMAA_Weights)}; break;
        case Pass::Resolve:  d.PS = {g_SMAA_Resolve, sizeof(g_SMAA_Resolve)}; break;
        }
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask                         = UINT_MAX;
        d.RasterizerState.FillMode           = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode           = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable    = TRUE;
        d.PrimitiveTopologyType              = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets                   = 1;
        d.RTVFormats[0]                      = fmt;
        d.SampleDesc.Count                   = 1;

        ComPtr<ID3D12PipelineState> pso;
        const HRESULT hr = m_host->GetD3D12Device()->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) {
            m_host->Log(LogLevel::Error, "PostFX: PSO creation failed for format %d (0x%08lX)", fmt, hr);
        }
        m_psos[key] = pso;
        return pso.Get();
    }

    IHost*                                                    m_host = nullptr;
    bool                                                      m_enabled = true;
    bool                                                      m_broken = false;
    int                                                       m_priority = 500;
    Params                                                    m_params = {};
    ComPtr<ID3D12RootSignature>                               m_rootSig;
    ComPtr<ID3D12DescriptorHeap>                              m_srvHeap, m_rtvHeap;
    UINT                                                      m_srvInc = 0, m_rtvInc = 0;
    UINT                                                      m_ring = 0;
    std::unordered_map<UINT, ComPtr<ID3D12PipelineState>> m_psos;
    bool m_smaa = false;
    UINT m_width = 0, m_height = 0;
    Lookup m_area, m_search;
    ComPtr<ID3D12Resource> m_edges, m_weights;
};

}

BULLYDX12_DECLARE_EXTENSION(PostFX)
