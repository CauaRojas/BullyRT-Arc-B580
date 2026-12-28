#pragma once
#include "../Common.h"
#include "BufferUse.h"

#include <atomic>

namespace bdx12 {

class Direct3D9Proxy;

class Device9Proxy final : public IDirect3DDevice9 {
public:
    Device9Proxy(IDirect3DDevice9* real, Direct3D9Proxy* d3d, const D3DPRESENT_PARAMETERS* pp, HWND focus,
                 UINT adapter, D3DDEVTYPE type);

    // What the game gets: the proxy itself, or with a render thread a device that records for it.
    static IDirect3DDevice9* GameDevice(Device9Proxy* device, bool renderThread);
    static IDirect3DDevice9* RecordingDevice();
    static void              RunInOrder(void (*function)(void*), void* context);

    IDirect3DDevice9* Real() const { return m_real; }
    // A state block was applied: the device, not the shadow, knows what is bound.
    void MarkStateDirty()
    {
        m_stateDirty = true;
        m_vsSet = m_psSet = false;
        ForgetDeviceState();
    }

    HRESULT IssueDraw(const DrawCallInfo& draw, const DrawReplacement* replacement);
    // Afterwards the device holds exactly what the game set: its shaders, its constants, no extra targets.
    void    RestoreGameState();
    // Render thread: whether bytes of a buffer were left alone by every draw that can still be under way.
    void    TrackUse() { m_trackUse = true; }
    bool    Quiet(const void* buffer, UINT offset, UINT size) const { return m_trackUse && m_use.Quiet(buffer, offset, size ? offset + size : UINT32_MAX); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override;
    UINT    STDMETHODCALLTYPE GetAvailableTextureMem() override;
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override;
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** ppD3D9) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* pCaps) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode) override;
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* pParameters) override;
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9* pCursorBitmap) override;
    void    STDMETHODCALLTYPE SetCursorPosition(int X, int Y, DWORD Flags) override;
    BOOL    STDMETHODCALLTYPE ShowCursor(BOOL bShow) override;
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DSwapChain9** pSwapChain) override;
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9** pSwapChain) override;
    UINT    STDMETHODCALLTYPE GetNumberOfSwapChains() override;
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pPresentationParameters) override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* pSourceRect, const RECT* pDestRect, HWND hDestWindowOverride, const RGNDATA* pDirtyRegion) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9** ppBackBuffer) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus) override;
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL bEnableDialogs) override;
    void    STDMETHODCALLTYPE SetGammaRamp(UINT iSwapChain, DWORD Flags, const D3DGAMMARAMP* pRamp) override;
    void    STDMETHODCALLTYPE GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP* pRamp) override;
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* pSourceSurface, const RECT* pSourceRect, IDirect3DSurface9* pDestinationSurface, const POINT* pDestPoint) override;
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* pSourceTexture, IDirect3DBaseTexture9* pDestinationTexture) override;
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9* pDestSurface) override;
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* pSourceSurface, const RECT* pSourceRect, IDirect3DSurface9* pDestSurface, const RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter) override;
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* pSurface, const RECT* pRect, D3DCOLOR color) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9** ppRenderTarget) override;
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil) override;
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override;
    HRESULT STDMETHODCALLTYPE EndScene() override;
    HRESULT STDMETHODCALLTYPE Clear(DWORD Count, const D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE State, const D3DMATRIX* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix) override;
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE State, const D3DMATRIX* pMatrix) override;
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* pViewport) override;
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* pViewport) override;
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* pMaterial) override;
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* pMaterial) override;
    HRESULT STDMETHODCALLTYPE SetLight(DWORD Index, const D3DLIGHT9* pLight) override;
    HRESULT STDMETHODCALLTYPE GetLight(DWORD Index, D3DLIGHT9* pLight) override;
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD Index, BOOL Enable) override;
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD Index, BOOL* pEnable) override;
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD Index, const float* pPlane) override;
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD Index, float* pPlane) override;
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE State, DWORD Value) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE State, DWORD* pValue) override;
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9** ppSB) override;
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** ppSB) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* pClipStatus) override;
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* pClipStatus) override;
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD* pValue) override;
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value) override;
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD* pValue) override;
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* pNumPasses) override;
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT PaletteNumber, const PALETTEENTRY* pEntries) override;
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT PaletteNumber, PALETTEENTRY* pEntries) override;
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT PaletteNumber) override;
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* PaletteNumber) override;
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* pRect) override;
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* pRect) override;
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL bSoftware) override;
    BOOL    STDMETHODCALLTYPE GetSoftwareVertexProcessing() override;
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float nSegments) override;
    float   STDMETHODCALLTYPE GetNPatchMode() override;
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, const void* pVertexStreamZeroData, UINT VertexStreamZeroStride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, const void* pIndexData, D3DFORMAT IndexDataFormat, const void* pVertexStreamZeroData, UINT VertexStreamZeroStride) override;
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT SrcStartIndex, UINT DestIndex, UINT VertexCount, IDirect3DVertexBuffer9* pDestBuffer, IDirect3DVertexDeclaration9* pVertexDecl, DWORD Flags) override;
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* pVertexElements, IDirect3DVertexDeclaration9** ppDecl) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl) override;
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** ppDecl) override;
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD FVF) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* pFVF) override;
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* pFunction, IDirect3DVertexShader9** ppShader) override;
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* pShader) override;
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** ppShader) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT StartRegister, const float* pConstantData, UINT Vector4fCount) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT StartRegister, const int* pConstantData, UINT Vector4iCount) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT StartRegister, const BOOL* pConstantData, UINT BoolCount) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT StartRegister, BOOL* pConstantData, UINT BoolCount) override;
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData, UINT OffsetInBytes, UINT Stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9** ppStreamData, UINT* pOffsetInBytes, UINT* pStride) override;
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT StreamNumber, UINT Setting) override;
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT StreamNumber, UINT* pSetting) override;
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* pIndexData) override;
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ppIndexData) override;
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* pFunction, IDirect3DPixelShader9** ppShader) override;
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* pShader) override;
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** ppShader) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT StartRegister, const float* pConstantData, UINT Vector4fCount) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT StartRegister, const int* pConstantData, UINT Vector4iCount) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT StartRegister, const BOOL* pConstantData, UINT BoolCount) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT StartRegister, BOOL* pConstantData, UINT BoolCount) override;
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT Handle, const float* pNumSegs, const D3DRECTPATCH_INFO* pRectPatchInfo) override;
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT Handle, const float* pNumSegs, const D3DTRIPATCH_INFO* pTriPatchInfo) override;
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT Handle) override;
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) override;

private:
    ~Device9Proxy();

    struct Shadow {
        IDirect3DVertexShader9*      vs = nullptr;
        IDirect3DPixelShader9*       ps = nullptr;
        uint64_t                     vsHash = 0;
        uint64_t                     psHash = 0;
        IDirect3DVertexBuffer9*      stream[4] = {};
        UINT                         offset[4] = {};
        UINT                         stride[4] = {};
        IDirect3DIndexBuffer9*       indices = nullptr;
        IDirect3DVertexDeclaration9* decl = nullptr;
        DWORD                        fvf = 0;
        IDirect3DBaseTexture9*       textures[8] = {};
        IDirect3DSurface9*           rt0 = nullptr;
        IDirect3DSurface9*           ds = nullptr;
        float                        vsConst[256 * 4] = {};
        float                        psConst[224 * 4] = {};
        D3DMATRIX                    world = {}, view = {}, proj = {};
        DWORD                        renderStates[256] = {};
        D3DVIEWPORT9                 viewport = {};
    };

    DeviceInfo MakeDeviceInfo() const;
    void       ResetShadow();
    void       RefreshShadowFromDevice();
    void       RefreshDeclaration();
    DrawResult NotifyDraw(DrawKind kind, D3DPRIMITIVETYPE type, INT baseVertex, UINT minVertex, UINT numVertices,
                          UINT start, UINT primCount);
    void       OnDeviceGoingAway();
    void       NoteUse(int64_t firstVertex, UINT vertices, bool indexed);

    // What the real device is known to hold, so that a call that changes nothing never reaches the runtime. An entry
    // counts only while its stamp equals the current epoch; one increment forgets everything.
    // Render states, sampler states and shader constants wait for the next draw that is really issued: m_s and m_sampler
    // hold what the game wants, m_known what the device has, and the dirty bits where the two may differ. The stamps of
    // the constants mean that m_s has the register's value, sent or not. Objects are bound at once: keeping a pending
    // one alive costs as much as binding it.
    struct Known {
        DWORD                        renderValue[256] = {};
        uint32_t                     renderState[256] = {};
        uint32_t                     samplerStamp[16][14] = {};
        DWORD                        sampler[16][14] = {};
        uint32_t                     stageStamp[8][33] = {};
        DWORD                        stage[8][33] = {};
        uint32_t                     vsConst[256] = {};
        uint32_t                     psConst[224] = {};
        uint32_t                     transform[3] = {};
        uint32_t                     viewport = 0;
        uint32_t                     fvf = 0;
        // Bound objects also expire when any object is created: a new one may live at the address of a freed one.
        uint32_t                     textureStamp[16] = {};
        IDirect3DBaseTexture9*       texture[16] = {};
        uint32_t                     stream[4] = {};
        uint32_t                     indices = 0;
        uint32_t                     decl = 0;
    };
    // Registers waiting to be sent, all of them inside [low, high).
    struct DirtyRegisters {
        uint32_t bits[8] = {};
        UINT     low = 256, high = 0;
        void Mark(UINT start, UINT count)
        {
            if (!count) return;
            low  = std::min(low, start);
            high = std::max(high, start + count);
            for (UINT i = start; i < start + count; ++i) bits[i >> 5] |= 1u << (i & 31);
        }
    };
    struct HashEntry { IUnknown* shader = nullptr; uint64_t hash = 0; };
    struct Counters {
        uint64_t frames = 0, draws = 0, replaced = 0;
        uint64_t sent[8] = {}, same[8] = {};  // same: calls that never reached the device
    };
    enum Call { kCallRender, kCallSampler, kCallStage, kCallTexture, kCallGeometry, kCallTransform, kCallConstants, kCallShader };

    template <typename T>
    HRESULT    Created(HRESULT hr, T** object)
    {
        if (FAILED(hr) || !object || !*object) return hr;
        m_created.fetch_add(1, std::memory_order_release);
        if (m_renderThread && GetCurrentThreadId() != m_renderThread) m_createdElsewhere.fetch_add(1, std::memory_order_relaxed);
        return hr;
    }
    void       ForgetDeviceState();
    uint32_t   ObjectEpoch();
    bool       Same(Call call, bool same) { ++(same ? m_count.same : m_count.sent)[call]; return same; }
    uint64_t   HashOf(IUnknown* shader);
    HRESULT    BindVertexShader(IDirect3DVertexShader9* shader);
    HRESULT    BindPixelShader(IDirect3DPixelShader9* shader);
    void       BindGameShaders();
    HRESULT    SendRenderState(UINT state, DWORD value);
    HRESULT    ApplyOverrides(const RenderStateOverride* states, UINT count);
    void       FlushRenderStates();
    void       FlushSamplers();
    void       FlushVertexConstants();
    void       FlushPixelConstants();
    void       FlushState();
    void       DropPendingState();
    void       NoteSendFailure(const char* what, HRESULT hr);
    HRESULT    BindExtraTargets(IDirect3DSurface9* const targets[3]);
    void       ReleaseExtraTargets();
    HRESULT    SetOverlay(UINT start, const float* data, UINT count);
    void       RemoveOverlay();
    void       ReleaseShaderHolds();
    void       ReportCounters();

    IDirect3DDevice9*     m_real;
    Direct3D9Proxy*       m_d3d;
    D3DPRESENT_PARAMETERS m_pp = {};
    HWND                  m_focus;
    UINT                  m_adapter;
    D3DDEVTYPE            m_type;
    volatile LONG         m_refs = 1;
    bool                  m_inStateBlockRecord = false;
    bool                  m_stateDirty = false;
    bool                  m_declDirty = false;
    Shadow                m_s;
    BufferUse             m_use;
    bool                  m_trackUse = false;
    bool                  m_hiddenStreams = false;  // the game binds buffers that m_s does not show

    Known                 m_known;
    DWORD                 m_sampler[16][14] = {};
    uint32_t              m_renderDirty[8] = {};
    uint16_t              m_samplerDirty[16] = {};
    uint32_t              m_samplersDirty = 0;  // one bit per sampler with a bit set above
    DirtyRegisters        m_vsDirty;
    DirtyRegisters        m_psDirty;
    uint32_t              m_sendFailures = 0;
    uint32_t              m_epoch = 1;
    uint32_t              m_objectEpoch = 1;
    uint32_t              m_createdSeen = 0;
    std::atomic<uint32_t> m_created{0};  // other threads may load resources
    std::atomic<uint32_t> m_createdElsewhere{0};
    std::atomic<DWORD>    m_renderThread{0};

    // The game's shaders are bound when a draw needs them, not when it sets them: most draws are issued with a patched
    // pair instead. The references keep them alive in between, as the device would have.
    ComPtr<IDirect3DVertexShader9> m_vsHold;
    ComPtr<IDirect3DPixelShader9>  m_psHold;
    bool                    m_vsPending = false, m_psPending = false;  // the device does not hold the game's shader yet
    bool                    m_vsSet = false, m_psSet = false;          // m_s.vs / m_s.ps is what the game last set
    IDirect3DVertexShader9* m_boundVs = nullptr;
    IDirect3DPixelShader9*  m_boundPs = nullptr;
    bool                    m_boundVsKnown = false, m_boundPsKnown = false;

    static constexpr UINT kMaxOverlay = 4;
    float                 m_overlay[kMaxOverlay * 4] = {};
    UINT                  m_overlayStart = 0, m_overlayCount = 0;
    IDirect3DSurface9*    m_extra[3] = {};  // the device holds the references while they are bound

    HashEntry             m_hashes[256];
    uint32_t              m_hashVersion = 0;
    Counters              m_count;
};

}
