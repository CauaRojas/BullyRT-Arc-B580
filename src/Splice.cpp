#include "Splice.h"
#include "Config.h"
#include "D3D12Context.h"
#include "ExtensionManager.h"
#include "Pace.h"

#include <atomic>
#include <memory>

namespace bdx12::splice {
namespace {

// Slots of the ID3D12GraphicsCommandList table.
enum Slot : UINT {
    kClose = 9, kReset = 10, kClearState = 11, kDraw = 12, kDrawIndexed = 13, kCopyTexture = 16, kCopyResource = 17, kResolve = 19,
    kTopology = 20, kViewports = 21, kScissors = 22, kBlendFactor = 23, kStencilRef = 24, kPipeline = 25, kBarrier = 26,
    kHeaps = 28, kComputeSignature = 29, kSignature = 30, kTable = 32, kConstant = 34, kConstants = 36, kCbv = 38, kSrv = 40,
    kUav = 42, kIndexBuffer = 43, kVertexBuffers = 44, kStreamOut = 45, kTargets = 46, kBeginQuery = 52, kEndQuery = 53,
    kPredication = 55, kDepthBounds = 62, kSamplePositions = 63, kBeginPass = 68, kEndPass = 69, kNewBarrier = 80,
    kTwoStencilRefs = 81, kDepthBias = 82, kStripCut = 83, kMaxSlots = 96,
};
enum Refusal : LONG { kNone, kNotWatched, kOpenQuery, kUnsupported, kUnknownState, kNoList, kCloseFailed, kLost, kRefusals };
const char* const kRefusalNames[kRefusals] = {"", "the list was not seen from its start", "a query is open", "state that cannot be carried over",
                                              "a resource is in an unknown state", "no command list", "the runtime's list failed", "the marker never arrived"};

struct RootParameter {
    enum Kind : uint8_t { kUnset, kHeapTable, kBufferCbv, kBufferSrv, kBufferUav, kValues } kind = kUnset;
    uint32_t mask = 0;
    uint64_t address = 0;
    uint32_t values[32];
};
// What the open list of the runtime has bound, to start its successor the same way.
struct Bound {
    bool                          complete = false, unsupported = false;
    int                           queries = 0;
    ID3D12PipelineState*          pipeline = nullptr;
    ID3D12RootSignature*          signature = nullptr;
    ID3D12DescriptorHeap*         heaps[2] = {};
    UINT                          heapCount = 0;
    RootParameter                 root[64];
    UINT                          rootCount = 0;
    D3D12_VERTEX_BUFFER_VIEW      vertexBuffers[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
    UINT                          vertexBufferCount = 0;
    D3D12_INDEX_BUFFER_VIEW       indexBuffer = {};
    bool                          hasIndexBuffer = false;
    D3D12_PRIMITIVE_TOPOLOGY      topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_CPU_DESCRIPTOR_HANDLE   targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}, depth = {};
    UINT                          targetCount = 0;
    BOOL                          targetRange = FALSE;
    bool                          hasDepth = false, hasTargets = false;
    D3D12_VIEWPORT                viewports[16];
    D3D12_RECT                    scissors[16];
    UINT                          viewportCount = 0, scissorCount = 0;
    float                         blend[4];
    bool                          hasBlend = false;
    UINT                          stencilRef = 0;
    float                         depthBounds[2];
    bool                          hasDepthBounds = false;
    float                         depthBias[3];
    bool                          hasDepthBias = false;
    UINT                          stripCut = 0;

    void Restart(ID3D12PipelineState* initial)
    {
        for (UINT i = 0; i < rootCount; ++i) { root[i].kind = RootParameter::kUnset; root[i].mask = 0; }
        rootCount = heapCount = vertexBufferCount = targetCount = viewportCount = scissorCount = 0;
        unsupported = hasIndexBuffer = hasDepth = hasTargets = hasBlend = hasDepthBounds = hasDepthBias = false;
        queries = 0;
        pipeline = initial;
        signature = nullptr;
        topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        stencilRef = stripCut = 0;
        complete = true;
    }
    RootParameter* Root(UINT i, RootParameter::Kind kind)
    {
        if (i >= 64) { unsupported = true; return nullptr; }
        if (i >= rootCount) rootCount = i + 1;
        RootParameter& p = root[i];
        if (p.kind != kind) { p.kind = kind; p.mask = 0; }
        return &p;
    }
};

constexpr D3D12_RESOURCE_STATES kUnknown = static_cast<D3D12_RESOURCE_STATES>(-1);
struct Watched {
    ID3D12Resource* volatile resource = nullptr;
    D3D12_RESOURCE_STATES    state[2] = {kUnknown, kUnknown};  // two: depth and stencil are separate subresources
};

struct List {
    ComPtr<ID3D12CommandAllocator>    allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::atomic<uint64_t>             fence{0};  // kBusy until the submission it goes with is known
};
constexpr uint64_t kBusy = ~0ull;

struct Queued {
    SpliceJob job;
    ShowJob   show;
    bool      probe = false;
    uint64_t  frame = 0;
};
struct Marker {
    D3DFORMAT                 format = D3DFMT_UNKNOWN;
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    ID3D12Resource*           resource = nullptr;
};

void*                g_original[kMaxSlots] = {};
UINT                 g_slots = 0;
void**               g_table = nullptr;
void*                g_originalExecute = nullptr;
ID3D12Device*        g_device = nullptr;
ID3D12CommandQueue*  g_queue = nullptr;
bool                 g_installed = false, g_logged = false;
LONG                 g_reported = 0;
std::atomic<bool>    g_off{false};
std::atomic<LONG>    g_refusal{kNone};
std::atomic<LONG>    g_last{kNone};  // of the last marker, probes included
std::atomic<LONG>    g_good{0};
std::atomic<LONG>    g_refusals{0};

// The runtime's open list, and the list its calls really go to since the last splice.
void* volatile       g_from = nullptr;
void* volatile       g_to = nullptr;
void* volatile       g_current = nullptr;
Bound                g_bound;
bool                 g_dropNext = false;

std::atomic<void*>   g_own[256];
std::atomic<UINT>    g_ownCount{0};
Watched              g_watched[16];
Marker               g_markers[4];

SRWLOCK                             g_poolLock = SRWLOCK_INIT;  // never held while calling D3D9
std::vector<std::unique_ptr<List>>  g_pool;
ComPtr<ID3D12Fence>                 g_fence;
std::atomic<uint64_t>               g_fenceNext{0};

// The runtime frees what its lists used only when it submits one. Unwrapping made it, and so does presenting to a window that
// shows; to a covered or minimised one maybe not, and then a single list would grow until the address space runs out.
constexpr UINT        kQuietFrames = 3;
std::atomic<uint32_t> g_submits{0};  // lists the runtime submitted by itself
uint32_t              g_submitsSeen = 0;
uint64_t              g_frameSeen = 0;
UINT                  g_quiet = 0, g_stops = 0;

bool                  g_showing = false;  // frames are presented by a job, so the worker may still be busy with the last one
Queued                g_jobs[32];
std::atomic<uint32_t> g_posted{0}, g_served{0};

template <typename... A>
struct Call {
    using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, A...);
};
template <typename... A, typename... B>
void Original(UINT slot, Call<A...>, ID3D12GraphicsCommandList* list, B... args)
{
    reinterpret_cast<typename Call<A...>::Fn>(g_original[slot])(list, static_cast<A>(args)...);
}

ID3D12GraphicsCommandList* Real(ID3D12GraphicsCommandList* l) { return l == g_from ? static_cast<ID3D12GraphicsCommandList*>(g_to) : l; }

bool IsOwn(void* l)
{
    const UINT n = g_ownCount.load(std::memory_order_acquire);
    for (UINT i = 0; i < n && i < std::size(g_own); ++i) if (g_own[i].load(std::memory_order_relaxed) == l) return true;
    return false;
}

// With the debug layer every method calls the same one of the object it wraps; only the outer call counts.
thread_local int t_depth = 0;
struct Outermost {
    const bool yes = t_depth++ == 0;
    ~Outermost() { --t_depth; }
};

// True for the list the runtime records the game into. There is one; a second would show up in HookReset.
bool Current(ID3D12GraphicsCommandList* l)
{
    if (l == g_current) return true;
    if (g_current || IsOwn(l) || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    g_current = l;
    g_bound.Restart(nullptr);
    g_bound.complete = false;
    return true;
}

List* Take()
{
    AcquireSRWLockExclusive(&g_poolLock);
    const uint64_t done = g_fence->GetCompletedValue();
    List* found = nullptr;
    for (auto& l : g_pool) {
        if (l->fence.load() > done) continue;
        if (FAILED(l->allocator->Reset()) || FAILED(l->list->Reset(l->allocator.Get(), nullptr))) continue;
        found = l.get();
        break;
    }
    if (!found && g_pool.size() < 96) {
        auto l = std::make_unique<List>();
        if (SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&l->allocator))) &&
            SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, l->allocator.Get(), nullptr, IID_PPV_ARGS(&l->list)))) {
            l->list->SetName(L"BullyDX12 Spliced List");
            Own(l->list.Get());
            found = l.get();
            g_pool.push_back(std::move(l));
        }
    }
    if (found) found->fence = kBusy;
    ReleaseSRWLockExclusive(&g_poolLock);
    return found;
}
void Submitted(ID3D12CommandList* list, uint64_t fence)
{
    if (!list) return;
    AcquireSRWLockShared(&g_poolLock);
    for (auto& l : g_pool) if (l->list.Get() == list) l->fence = fence;
    ReleaseSRWLockShared(&g_poolLock);
}
HRESULT CloseReal(ID3D12GraphicsCommandList* l)
{
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*)>(g_original[kClose])(l);
}
void Execute(UINT count, ID3D12CommandList* const* lists)
{
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(g_originalExecute)(g_queue, count, lists);
}

void Rebind(ID3D12GraphicsCommandList* l)
{
    const Bound& b = g_bound;
    if (b.heapCount) Original(kHeaps, Call<UINT, ID3D12DescriptorHeap* const*>{}, l, b.heapCount, b.heaps);
    if (b.signature) {
        Original(kSignature, Call<ID3D12RootSignature*>{}, l, b.signature);
        for (UINT i = 0; i < b.rootCount; ++i) {
            const RootParameter& p = b.root[i];
            switch (p.kind) {
            case RootParameter::kHeapTable: Original(kTable, Call<UINT, D3D12_GPU_DESCRIPTOR_HANDLE>{}, l, i, D3D12_GPU_DESCRIPTOR_HANDLE{p.address}); break;
            case RootParameter::kBufferCbv: Original(kCbv, Call<UINT, D3D12_GPU_VIRTUAL_ADDRESS>{}, l, i, p.address); break;
            case RootParameter::kBufferSrv: Original(kSrv, Call<UINT, D3D12_GPU_VIRTUAL_ADDRESS>{}, l, i, p.address); break;
            case RootParameter::kBufferUav: Original(kUav, Call<UINT, D3D12_GPU_VIRTUAL_ADDRESS>{}, l, i, p.address); break;
            case RootParameter::kValues:
                for (UINT v = 0; v < 32; ++v) if (p.mask >> v & 1) Original(kConstant, Call<UINT, UINT, UINT>{}, l, i, p.values[v], v);
                break;
            case RootParameter::kUnset: break;
            }
        }
    }
    if (b.pipeline) Original(kPipeline, Call<ID3D12PipelineState*>{}, l, b.pipeline);
    if (b.vertexBufferCount) Original(kVertexBuffers, Call<UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*>{}, l, 0u, b.vertexBufferCount, b.vertexBuffers);
    if (b.hasIndexBuffer) Original(kIndexBuffer, Call<const D3D12_INDEX_BUFFER_VIEW*>{}, l, &b.indexBuffer);
    if (b.topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) Original(kTopology, Call<D3D12_PRIMITIVE_TOPOLOGY>{}, l, b.topology);
    if (b.viewportCount) Original(kViewports, Call<UINT, const D3D12_VIEWPORT*>{}, l, b.viewportCount, b.viewports);
    if (b.scissorCount) Original(kScissors, Call<UINT, const D3D12_RECT*>{}, l, b.scissorCount, b.scissors);
    if (b.hasTargets)
        Original(kTargets, Call<UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*>{}, l, b.targetCount,
                 b.targetCount ? b.targets : nullptr, b.targetRange, b.hasDepth ? &b.depth : nullptr);
    if (b.hasBlend) Original(kBlendFactor, Call<const FLOAT*>{}, l, b.blend);
    if (b.stencilRef) Original(kStencilRef, Call<UINT>{}, l, b.stencilRef);
    if (b.hasDepthBounds) Original(kDepthBounds, Call<FLOAT, FLOAT>{}, l, b.depthBounds[0], b.depthBounds[1]);
    if (b.hasDepthBias) Original(kDepthBias, Call<FLOAT, FLOAT, FLOAT>{}, l, b.depthBias[0], b.depthBias[1], b.depthBias[2]);
    if (b.stripCut) Original(kStripCut, Call<UINT>{}, l, b.stripCut);
}

struct Barriers {
    D3D12_RESOURCE_BARRIER b[2 * std::size(SpliceJob{}.resources) + 2];
    UINT                   n = 0;
    void Add(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if (from == to) return;
        b[n]                        = {};
        b[n].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[n].Transition.pResource   = r;
        b[n].Transition.Subresource = sub;
        b[n].Transition.StateBefore = from;
        b[n].Transition.StateAfter  = to;
        ++n;
    }
    void Put(ID3D12GraphicsCommandList* l)
    {
        if (n) Original(kBarrier, Call<UINT, const D3D12_RESOURCE_BARRIER*>{}, l, n, b);
        n = 0;
    }
};
const Watched* Watch(ID3D12Resource* r)
{
    for (const Watched& w : g_watched) if (w.resource == r) return &w;
    return nullptr;
}

void FinishWithout(const Queued& q)
{
    const SpliceJob& job = q.job;
    if (q.show.submitted) q.show.submitted(q.show.self, false);
    if (job.signal) g_queue->Signal(job.signal, job.signalValue);
    if (job.done) g_queue->Signal(job.done, job.doneValue);
    Submitted(job.before, 0);
    Submitted(job.after, 0);
}

// On the thread that translates, right after the marker went into `open`. `at` is what the marker was copied from.
Refusal Splice(ID3D12GraphicsCommandList* open, ID3D12Resource* at, const Queued& q)
{
    const SpliceJob& job = q.job;
    if (open != g_current || !g_bound.complete) return kNotWatched;
    if (g_bound.queries) return kOpenQuery;
    if (g_bound.unsupported) return kUnsupported;
    const Watched* watched[std::size(job.resources)] = {};
    for (UINT i = 0; i < job.resourceCount; ++i) {
        watched[i] = Watch(job.resources[i]);
        if (!watched[i] || watched[i]->state[0] == kUnknown || watched[i]->state[1] == kUnknown) return kUnknownState;
    }
    List* const lead = Take();
    List* const next = lead ? Take() : nullptr;
    if (!next) {
        if (lead) { CloseReal(lead->list.Get()); lead->fence = 0; }
        return kNoList;
    }

    auto transitions = [&](ID3D12GraphicsCommandList* l, bool back) {
        Barriers b;
        for (UINT i = 0; i < job.resourceCount; ++i) {
            const D3D12_RESOURCE_STATES s0 = watched[i]->state[0], s1 = watched[i]->state[1], common = D3D12_RESOURCE_STATE_COMMON;
            if (s0 == s1) {
                b.Add(job.resources[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, back ? common : s0, back ? s0 : common);
            } else {
                b.Add(job.resources[i], 0, back ? common : s0, back ? s0 : common);
                b.Add(job.resources[i], 1, back ? common : s1, back ? s1 : common);
            }
        }
        b.Put(l);
    };

    if (job.copyOfSurface) {
        // The marker left the surface readable as a copy source.
        Barriers b;
        b.Add(job.copyOfSurface, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        b.Put(lead->list.Get());
        Original(kCopyResource, Call<ID3D12Resource*, ID3D12Resource*>{}, lead->list.Get(), job.copyOfSurface, at);
        b.Add(job.copyOfSurface, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        b.Put(lead->list.Get());
    }
    const bool shows = q.show.record && q.show.record(q.show.self, lead->list.Get(), at);
    transitions(lead->list.Get(), false);

    ID3D12GraphicsCommandList* const real = Real(open);
    const bool split = real != open;
    Refusal result = kNone;
    ID3D12CommandList* first[3];
    UINT n = 0;
    if (SUCCEEDED(CloseReal(real))) first[n++] = real;
    else result = kCloseFailed;
    if (SUCCEEDED(CloseReal(lead->list.Get())) && result == kNone) first[n++] = lead->list.Get();
    else result = kCloseFailed;
    if (job.before && result == kNone) first[n++] = job.before;
    if (n) Execute(n, first);
    if (q.show.submitted) q.show.submitted(q.show.self, shows && result == kNone);
    if (job.signal) g_queue->Signal(job.signal, job.signalValue);
    if (result == kNone) {
        if (job.wait) g_queue->Wait(job.wait, job.waitValue);
        if (job.after) {
            ID3D12CommandList* second[] = {job.after};
            Execute(1, second);
        }
    }
    if (job.done) g_queue->Signal(job.done, job.doneValue);
    const uint64_t fence = ++g_fenceNext;
    g_queue->Signal(g_fence.Get(), fence);
    Submitted(lead->list.Get(), fence);
    Submitted(job.before, fence);
    Submitted(job.after, fence);
    if (split) Submitted(real, fence);

    if (result == kNone) transitions(next->list.Get(), true);
    Rebind(next->list.Get());
    g_to   = next->list.Get();
    g_from = open;
    return result;
}

void AtMarker(ID3D12GraphicsCommandList* open, ID3D12Resource* at)
{
    const uint32_t served = g_served.load();
    if (served == g_posted.load()) return;  // the runtime touching a marker for reasons of its own
    pace::Join(pace::Role::Runtime);
    const Queued& q = g_jobs[served % std::size(g_jobs)];
    const Refusal r = Splice(open, at, q);
    g_last = r;
    if (r == kNone) {
        ++g_good;
    } else {
        g_good = 0;
        if (!q.probe) {
            // Three more probes before the next real job; not for ever.
            g_refusal = r;
            if (r == kCloseFailed || ++g_refusals >= 3) g_off = true;
            g_dropNext = !q.job.keepNext;
        }
        if (r != kCloseFailed) FinishWithout(q);
    }
    g_served = served + 1;
}

bool Dropped(ID3D12GraphicsCommandList* l)
{
    if (!g_dropNext || l != g_current) return false;
    g_dropNext = false;
    return true;
}

void STDMETHODCALLTYPE HookCopyTexture(ID3D12GraphicsCommandList* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                       const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
{
    const Call<const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*> call;
    const Outermost outermost;
    for (const Marker& m : g_markers) {
        if (!m.resource || dst->pResource != m.resource) continue;
        Original(kCopyTexture, call, Real(l), dst, x, y, z, src, box);
        if (outermost.yes && !IsOwn(l)) AtMarker(l, src->pResource);
        return;
    }
    if (!Dropped(l)) Original(kCopyTexture, call, Real(l), dst, x, y, z, src, box);
}
void STDMETHODCALLTYPE HookCopyResource(ID3D12GraphicsCommandList* l, ID3D12Resource* dst, ID3D12Resource* src)
{
    if (!Dropped(l)) Original(kCopyResource, Call<ID3D12Resource*, ID3D12Resource*>{}, Real(l), dst, src);
}
void STDMETHODCALLTYPE HookResolve(ID3D12GraphicsCommandList* l, ID3D12Resource* dst, UINT ds, ID3D12Resource* src, UINT ss, DXGI_FORMAT f)
{
    if (!Dropped(l)) Original(kResolve, Call<ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT>{}, Real(l), dst, ds, src, ss, f);
}
void STDMETHODCALLTYPE HookDraw(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, UINT d)
{
    if (!Dropped(l)) Original(kDraw, Call<UINT, UINT, UINT, UINT>{}, Real(l), a, b, c, d);
}
void STDMETHODCALLTYPE HookDrawIndexed(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, INT d, UINT e)
{
    if (!Dropped(l)) Original(kDrawIndexed, Call<UINT, UINT, UINT, INT, UINT>{}, Real(l), a, b, c, d, e);
}

HRESULT STDMETHODCALLTYPE HookReset(ID3D12GraphicsCommandList* l, ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial)
{
    const Outermost outermost;
    if (l == g_from) g_from = nullptr;
    const HRESULT hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*)>(
        g_original[kReset])(l, allocator, initial);
    if (outermost.yes && !IsOwn(l) && l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_current = l;
        g_bound.Restart(initial);
        if (FAILED(hr)) g_bound.complete = false;
    }
    return hr;
}
void STDMETHODCALLTYPE HookClearState(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p)
{
    if (Current(l)) { const bool complete = g_bound.complete; g_bound.Restart(p); g_bound.complete = complete; }
    Original(kClearState, Call<ID3D12PipelineState*>{}, Real(l), p);
}
void STDMETHODCALLTYPE HookBarrier(ID3D12GraphicsCommandList* l, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    Original(kBarrier, Call<UINT, const D3D12_RESOURCE_BARRIER*>{}, Real(l), n, b);
    if (!Current(l)) return;
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        for (Watched& w : g_watched) {
            if (w.resource != b[i].Transition.pResource) continue;
            const D3D12_RESOURCE_STATES to = (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ? kUnknown : b[i].Transition.StateAfter;
            const UINT sub = b[i].Transition.Subresource;
            if (sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) w.state[0] = w.state[1] = to;
            else if (sub < 2) w.state[sub] = to;
        }
    }
}

// The rest only take note of what they bind.
void STDMETHODCALLTYPE HookTopology(ID3D12GraphicsCommandList* l, D3D12_PRIMITIVE_TOPOLOGY t)
{
    if (Current(l)) g_bound.topology = t;
    Original(kTopology, Call<D3D12_PRIMITIVE_TOPOLOGY>{}, Real(l), t);
}
void STDMETHODCALLTYPE HookViewports(ID3D12GraphicsCommandList* l, UINT n, const D3D12_VIEWPORT* v)
{
    if (Current(l) && n <= 16) { memcpy(g_bound.viewports, v, n * sizeof(*v)); g_bound.viewportCount = n; }
    Original(kViewports, Call<UINT, const D3D12_VIEWPORT*>{}, Real(l), n, v);
}
void STDMETHODCALLTYPE HookScissors(ID3D12GraphicsCommandList* l, UINT n, const D3D12_RECT* r)
{
    if (Current(l) && n <= 16) { memcpy(g_bound.scissors, r, n * sizeof(*r)); g_bound.scissorCount = n; }
    Original(kScissors, Call<UINT, const D3D12_RECT*>{}, Real(l), n, r);
}
void STDMETHODCALLTYPE HookBlendFactor(ID3D12GraphicsCommandList* l, const FLOAT* f)
{
    if (Current(l)) { g_bound.hasBlend = f != nullptr; if (f) memcpy(g_bound.blend, f, sizeof(g_bound.blend)); }
    Original(kBlendFactor, Call<const FLOAT*>{}, Real(l), f);
}
void STDMETHODCALLTYPE HookStencilRef(ID3D12GraphicsCommandList* l, UINT ref)
{
    if (Current(l)) g_bound.stencilRef = ref;
    Original(kStencilRef, Call<UINT>{}, Real(l), ref);
}
void STDMETHODCALLTYPE HookPipeline(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p)
{
    if (Current(l)) g_bound.pipeline = p;
    Original(kPipeline, Call<ID3D12PipelineState*>{}, Real(l), p);
}
void STDMETHODCALLTYPE HookHeaps(ID3D12GraphicsCommandList* l, UINT n, ID3D12DescriptorHeap* const* h)
{
    if (Current(l)) {
        if (n > 2) g_bound.unsupported = true;
        else { for (UINT i = 0; i < n; ++i) g_bound.heaps[i] = h[i]; g_bound.heapCount = n; }
    }
    Original(kHeaps, Call<UINT, ID3D12DescriptorHeap* const*>{}, Real(l), n, h);
}
void STDMETHODCALLTYPE HookComputeSignature(ID3D12GraphicsCommandList* l, ID3D12RootSignature* s)
{
    if (Current(l) && s) g_bound.unsupported = true;
    Original(kComputeSignature, Call<ID3D12RootSignature*>{}, Real(l), s);
}
void STDMETHODCALLTYPE HookSignature(ID3D12GraphicsCommandList* l, ID3D12RootSignature* s)
{
    if (Current(l) && g_bound.signature != s) {
        g_bound.signature = s;
        for (UINT i = 0; i < g_bound.rootCount; ++i) { g_bound.root[i].kind = RootParameter::kUnset; g_bound.root[i].mask = 0; }
        g_bound.rootCount = 0;
    }
    Original(kSignature, Call<ID3D12RootSignature*>{}, Real(l), s);
}
void STDMETHODCALLTYPE HookTable(ID3D12GraphicsCommandList* l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    if (Current(l)) if (RootParameter* p = g_bound.Root(i, RootParameter::kHeapTable)) p->address = h.ptr;
    Original(kTable, Call<UINT, D3D12_GPU_DESCRIPTOR_HANDLE>{}, Real(l), i, h);
}
template <UINT kSlot, RootParameter::Kind kKind>
void STDMETHODCALLTYPE HookRootBuffer(ID3D12GraphicsCommandList* l, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a)
{
    if (Current(l)) if (RootParameter* p = g_bound.Root(i, kKind)) p->address = a;
    Original(kSlot, Call<UINT, D3D12_GPU_VIRTUAL_ADDRESS>{}, Real(l), i, a);
}
void NoteValues(UINT i, UINT n, const void* data, UINT offset)
{
    RootParameter* p = g_bound.Root(i, RootParameter::kValues);
    if (!p) return;
    if (n > 32 || offset > 32 - n) { g_bound.unsupported = true; return; }
    memcpy(p->values + offset, data, n * 4);
    for (UINT v = 0; v < n; ++v) p->mask |= 1u << (offset + v);
}
void STDMETHODCALLTYPE HookConstant(ID3D12GraphicsCommandList* l, UINT i, UINT value, UINT offset)
{
    if (Current(l)) NoteValues(i, 1, &value, offset);
    Original(kConstant, Call<UINT, UINT, UINT>{}, Real(l), i, value, offset);
}
void STDMETHODCALLTYPE HookConstants(ID3D12GraphicsCommandList* l, UINT i, UINT n, const void* data, UINT offset)
{
    if (Current(l)) NoteValues(i, n, data, offset);
    Original(kConstants, Call<UINT, UINT, const void*, UINT>{}, Real(l), i, n, data, offset);
}
void STDMETHODCALLTYPE HookIndexBuffer(ID3D12GraphicsCommandList* l, const D3D12_INDEX_BUFFER_VIEW* v)
{
    if (Current(l)) { g_bound.hasIndexBuffer = v != nullptr; if (v) g_bound.indexBuffer = *v; }
    Original(kIndexBuffer, Call<const D3D12_INDEX_BUFFER_VIEW*>{}, Real(l), v);
}
void STDMETHODCALLTYPE HookVertexBuffers(ID3D12GraphicsCommandList* l, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v)
{
    if (Current(l) && start + n <= std::size(g_bound.vertexBuffers)) {
        for (UINT i = g_bound.vertexBufferCount; i < start; ++i) g_bound.vertexBuffers[i] = {};
        for (UINT i = 0; i < n; ++i) g_bound.vertexBuffers[start + i] = v ? v[i] : D3D12_VERTEX_BUFFER_VIEW{};
        if (start + n > g_bound.vertexBufferCount) g_bound.vertexBufferCount = start + n;
    }
    Original(kVertexBuffers, Call<UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*>{}, Real(l), start, n, v);
}
void STDMETHODCALLTYPE HookStreamOut(ID3D12GraphicsCommandList* l, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v)
{
    if (Current(l) && v) for (UINT i = 0; i < n; ++i) if (v[i].BufferLocation) g_bound.unsupported = true;
    Original(kStreamOut, Call<UINT, UINT, const D3D12_STREAM_OUTPUT_BUFFER_VIEW*>{}, Real(l), start, n, v);
}
void STDMETHODCALLTYPE HookTargets(ID3D12GraphicsCommandList* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* t, BOOL range, const D3D12_CPU_DESCRIPTOR_HANDLE* d)
{
    if (Current(l) && n <= std::size(g_bound.targets)) {
        for (UINT i = 0; t && i < (range ? (n ? 1u : 0u) : n); ++i) g_bound.targets[i] = t[i];
        g_bound.targetCount = t ? n : 0;
        g_bound.targetRange = range;
        g_bound.hasDepth    = d != nullptr;
        if (d) g_bound.depth = *d;
        g_bound.hasTargets = true;
    }
    Original(kTargets, Call<UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*>{}, Real(l), n, t, range, d);
}
void STDMETHODCALLTYPE HookBeginQuery(ID3D12GraphicsCommandList* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i)
{
    if (Current(l)) ++g_bound.queries;
    Original(kBeginQuery, Call<ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT>{}, Real(l), h, t, i);
}
void STDMETHODCALLTYPE HookEndQuery(ID3D12GraphicsCommandList* l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i)
{
    if (Current(l) && t != D3D12_QUERY_TYPE_TIMESTAMP) --g_bound.queries;
    Original(kEndQuery, Call<ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT>{}, Real(l), h, t, i);
}
void STDMETHODCALLTYPE HookPredication(ID3D12GraphicsCommandList* l, ID3D12Resource* r, UINT64 offset, D3D12_PREDICATION_OP op)
{
    if (Current(l) && r) g_bound.unsupported = true;
    Original(kPredication, Call<ID3D12Resource*, UINT64, D3D12_PREDICATION_OP>{}, Real(l), r, offset, op);
}
void STDMETHODCALLTYPE HookDepthBounds(ID3D12GraphicsCommandList* l, FLOAT a, FLOAT b)
{
    if (Current(l)) { g_bound.depthBounds[0] = a; g_bound.depthBounds[1] = b; g_bound.hasDepthBounds = true; }
    Original(kDepthBounds, Call<FLOAT, FLOAT>{}, Real(l), a, b);
}
void STDMETHODCALLTYPE HookSamplePositions(ID3D12GraphicsCommandList* l, UINT n, UINT pixels, D3D12_SAMPLE_POSITION* p)
{
    if (Current(l) && n) g_bound.unsupported = true;
    Original(kSamplePositions, Call<UINT, UINT, D3D12_SAMPLE_POSITION*>{}, Real(l), n, pixels, p);
}
void STDMETHODCALLTYPE HookBeginPass(ID3D12GraphicsCommandList* l, UINT n, const void* t, const void* d, UINT f)
{
    if (Current(l)) g_bound.unsupported = true;
    Original(kBeginPass, Call<UINT, const void*, const void*, UINT>{}, Real(l), n, t, d, f);
}
void STDMETHODCALLTYPE HookNewBarrier(ID3D12GraphicsCommandList* l, UINT n, const void* groups)
{
    if (Current(l)) g_bound.unsupported = true;  // the states followed above say nothing about these
    Original(kNewBarrier, Call<UINT, const void*>{}, Real(l), n, groups);
}
void STDMETHODCALLTYPE HookTwoStencilRefs(ID3D12GraphicsCommandList* l, UINT front, UINT back)
{
    if (Current(l)) { g_bound.stencilRef = front; if (front != back) g_bound.unsupported = true; }
    Original(kTwoStencilRefs, Call<UINT, UINT>{}, Real(l), front, back);
}

void STDMETHODCALLTYPE HookDepthBias(ID3D12GraphicsCommandList* l, FLOAT bias, FLOAT clamp, FLOAT slope)
{
    if (Current(l)) { g_bound.depthBias[0] = bias; g_bound.depthBias[1] = clamp; g_bound.depthBias[2] = slope; g_bound.hasDepthBias = true; }
    Original(kDepthBias, Call<FLOAT, FLOAT, FLOAT>{}, Real(l), bias, clamp, slope);
}
void STDMETHODCALLTYPE HookStripCut(ID3D12GraphicsCommandList* l, UINT value)
{
    if (Current(l)) g_bound.stripCut = value;
    Original(kStripCut, Call<UINT>{}, Real(l), value);
}

void STDMETHODCALLTYPE HookExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    auto original = reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(g_originalExecute);
    UINT at = n;
    if (q == g_queue && g_current) for (UINT i = 0; i < n; ++i) if (lists[i] == g_current) ++g_submits;
    if (g_from && q == g_queue) for (UINT i = 0; i < n; ++i) if (lists[i] == g_from) at = i;
    if (at == n) { original(q, n, lists); return; }
    // The front half of this list is with the GPU already.
    ID3D12CommandList* const tail = static_cast<ID3D12GraphicsCommandList*>(g_to);
    if (at) original(q, at, lists);
    original(q, 1, &tail);
    if (at + 1 < n) original(q, n - at - 1, lists + at + 1);
    const uint64_t fence = ++g_fenceNext;
    q->Signal(g_fence.Get(), fence);
    Submitted(tail, fence);
    g_from = nullptr;
}

// Every other method that records only needs the right list. jmp-through stubs: `this` is the first stack argument.
bool WriteStubs(void* (&stubs)[kMaxSlots], UINT slots)
{
    constexpr size_t kStub = 32;
    BYTE* code = static_cast<BYTE*>(VirtualAlloc(nullptr, kStub * kMaxSlots, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!code) return false;
    for (UINT s = kClose; s < slots; ++s) {
        BYTE* p = code + s * kStub;
        stubs[s] = p;
        auto bytes = [&](std::initializer_list<BYTE> b) { for (BYTE x : b) *p++ = x; };
        auto address = [&](const volatile void* a) { memcpy(p, &a, 4); p += 4; };
        bytes({0x8B, 0x44, 0x24, 0x04});              // mov eax, [esp+4]
        bytes({0x3B, 0x05}); address(&g_from);        // cmp eax, [g_from]
        bytes({0x75, 0x09});                          // jne +9
        bytes({0xA1}); address(&g_to);                // mov eax, [g_to]
        bytes({0x89, 0x44, 0x24, 0x04});              // mov [esp+4], eax
        bytes({0xFF, 0x25}); address(&g_original[s]);  // jmp [original]
    }
    DWORD old = 0;
    if (!VirtualProtect(code, kStub * kMaxSlots, PAGE_EXECUTE_READ, &old)) return false;
    FlushInstructionCache(GetCurrentProcess(), code, kStub * kMaxSlots);
    return true;
}

// The runtime creates its memory not resident and makes it so right before it submits the first list that uses it. A
// list submitted here would come before that, so everything starts resident. Residency is counted: when the runtime evicts
// something it only takes back its own count, and under pressure Windows pages as it does for any application.
void* g_originalHeap[2] = {};
void* g_originalCommitted[4] = {};
HRESULT STDMETHODCALLTYPE HookHeap(ID3D12Device* device, const D3D12_HEAP_DESC* desc, REFIID iid, void** out)
{
    const auto original = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**)>(g_originalHeap[0]);
    if (!desc) return original(device, desc, iid, out);
    D3D12_HEAP_DESC d = *desc;
    d.Flags &= ~D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT;
    return original(device, &d, iid, out);
}
HRESULT STDMETHODCALLTYPE HookHeap1(ID3D12Device* device, const D3D12_HEAP_DESC* desc, void* session, REFIID iid, void** out)
{
    const auto original = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, void*, REFIID, void**)>(g_originalHeap[1]);
    if (!desc) return original(device, desc, session, iid, out);
    D3D12_HEAP_DESC d = *desc;
    d.Flags &= ~D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT;
    return original(device, &d, session, iid, out);
}
bool Patch(void** entry, void* value);
bool KeepResident(ID3D12Device* device)
{
    // CreateCommittedResource and its versions 1 to 3 all take the flags as third argument.
    static const struct { IID iid; UINT committed, heap; } kVersions[] = {{__uuidof(ID3D12Device), 27, 28}, {__uuidof(ID3D12Device4), 53, 54},
                                                                        {__uuidof(ID3D12Device8), 69, 0},  {__uuidof(ID3D12Device10), 76, 0}};
    void** const table = *reinterpret_cast<void***>(device);
    BYTE* const code = static_cast<BYTE*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!code) return false;
    bool have[4] = {};
    for (UINT i = 0; i < 4; ++i) {
        ComPtr<IUnknown> x;
        if (FAILED(device->QueryInterface(kVersions[i].iid, reinterpret_cast<void**>(x.GetAddressOf())))) continue;
        if (static_cast<void*>(x.Get()) != static_cast<void*>(device)) return false;
        have[i] = true;
        g_originalCommitted[i] = table[kVersions[i].committed];
        BYTE* p = code + i * 32;
        const DWORD mask = ~static_cast<DWORD>(D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT);
        void* const* const target = &g_originalCommitted[i];
        const BYTE head[] = {0x81, 0x64, 0x24, 0x0C}, jump[] = {0xFF, 0x25};  // and dword [esp+12], mask; jmp [original]
        memcpy(p, head, 4); memcpy(p + 4, &mask, 4); memcpy(p + 8, jump, 2); memcpy(p + 10, &target, 4);
    }
    DWORD old = 0;
    if (!VirtualProtect(code, 4096, PAGE_EXECUTE_READ, &old)) return false;
    FlushInstructionCache(GetCurrentProcess(), code, 4096);
    g_originalHeap[0] = table[28];
    if (have[1]) g_originalHeap[1] = table[54];
    bool ok = Patch(&table[28], reinterpret_cast<void*>(&HookHeap)) && (!have[1] || Patch(&table[54], reinterpret_cast<void*>(&HookHeap1)));
    for (UINT i = 0; i < 4 && ok; ++i) if (have[i]) ok = Patch(&table[kVersions[i].committed], code + i * 32);
    return ok;
}

UINT CountSlots(ID3D12GraphicsCommandList* list)
{
    static const struct { IID iid; UINT slots; } kVersions[] = {
        {__uuidof(ID3D12GraphicsCommandList10), 86}, {__uuidof(ID3D12GraphicsCommandList9), 84}, {__uuidof(ID3D12GraphicsCommandList8), 82},
        {__uuidof(ID3D12GraphicsCommandList7), 81},  {__uuidof(ID3D12GraphicsCommandList6), 80}, {__uuidof(ID3D12GraphicsCommandList5), 79},
        {__uuidof(ID3D12GraphicsCommandList4), 77},  {__uuidof(ID3D12GraphicsCommandList3), 68}, {__uuidof(ID3D12GraphicsCommandList2), 67},
        {__uuidof(ID3D12GraphicsCommandList1), 66}};
    for (const auto& v : kVersions) {
        ComPtr<IUnknown> x;
        if (SUCCEEDED(list->QueryInterface(v.iid, reinterpret_cast<void**>(x.GetAddressOf()))) &&
            static_cast<void*>(x.Get()) == static_cast<void*>(list)) return v.slots;
    }
    return 60;
}

bool Patch(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    VirtualProtect(entry, sizeof(void*), old, &old);
    return true;
}

// Lives as long as the D3D9 resource it is attached to: the address of a released one can come back as another.
const GUID kPinGuid = {0x6d1f0c1e, 0x3b0a, 0x4b8e, {0x9a, 0x51, 0x7e, 0x20, 0x4d, 0xc3, 0x66, 0x0b}};
class PinTag final : public IUnknown {
public:
    PinTag(ID3D12Resource* r, UINT index) : resource(r), m_index(index) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = iid == __uuidof(IUnknown) ? this : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --m_refs;
        if (!n) {
            g_watched[m_index].resource = nullptr;
            D3D12Context::Get().DeferredRelease(resource.Detach());
            delete this;
        }
        return n;
    }
    ComPtr<ID3D12Resource> resource;
private:
    UINT               m_index;
    std::atomic<ULONG> m_refs{1};
};

Marker* MarkerFor(IDirect3DDevice9* device, IDirect3DSurface9* at)
{
    D3DSURFACE_DESC d;
    if (FAILED(at->GetDesc(&d)) || d.MultiSampleType != D3DMULTISAMPLE_NONE || d.Width < 4 || d.Height < 4) return nullptr;
    for (Marker& m : g_markers) {
        if (m.resource && m.format == d.Format) return &m;
        if (m.format != D3DFMT_UNKNOWN) continue;
        m.format = d.Format;
        if (FAILED(device->CreateTexture(4, 4, 1, D3DUSAGE_RENDERTARGET, d.Format, D3DPOOL_DEFAULT, &m.texture, nullptr)) ||
            FAILED(m.texture->GetSurfaceLevel(0, &m.surface))) return nullptr;
        m.resource = Pin(m.texture.Get());
        return m.resource ? &m : nullptr;
    }
    return nullptr;
}

// A full stop, as unwrapping always is: the worker catches up and the runtime submits what it has.
void Stop()
{
    for (Marker& m : g_markers) {
        if (!m.texture) continue;
        ComPtr<ID3D12Resource> r;
        if (SUCCEEDED(D3D12Context::Get().Unwrap(m.texture.Get(), &r))) D3D12Context::Get().Return(m.texture.Get());
        return;
    }
}

void StopIfQuiet()
{
    const uint64_t frame = ExtensionManager::Get().GetFrameIndex();
    if (frame == g_frameSeen) return;
    g_frameSeen = frame;
    const uint32_t submits = g_submits;
    if (submits != g_submitsSeen) { g_submitsSeen = submits; g_quiet = 0; return; }
    if (++g_quiet < kQuietFrames) return;
    g_quiet = 0;
    Stop();
    if (!(++g_stops & (g_stops - 1))) BDX_WARN("Splice: the runtime submitted nothing for %u frames, made it (%u times so far)", kQuietFrames, g_stops);
}

bool PostJob(IDirect3DDevice9* device, IDirect3DSurface9* at, const SpliceJob& job, bool probe, const ShowJob& show = {})
{
    Marker* const marker = MarkerFor(device, at);
    if (!marker) return false;
    if (g_posted - g_served >= std::size(g_jobs) - 1) Settle();
    if (g_off) return false;
    g_jobs[g_posted % std::size(g_jobs)] = {job, show, probe, ExtensionManager::Get().GetFrameIndex()};
    ++g_posted;
    const RECT r = {0, 0, 4, 4};
    if (SUCCEEDED(device->StretchRect(at, &r, marker->surface.Get(), nullptr, D3DTEXF_NONE))) return true;
    Settle();
    return false;
}

}

void Own(ID3D12GraphicsCommandList* list)
{
    const UINT i = g_ownCount.load();
    for (UINT k = 0; k < i && k < std::size(g_own); ++k) if (g_own[k] == list) return;
    if (i >= std::size(g_own)) { g_off = true; return; }
    g_own[i] = list;
    g_ownCount = i + 1;
}

Aside::Aside() { ++t_depth; }
Aside::~Aside() { --t_depth; }

bool Installed() { return g_installed; }
uint32_t Posted() { return g_posted; }
uint32_t Submits() { return g_submits; }
bool Served(uint32_t posted) { return static_cast<int32_t>(g_served - posted) >= 0; }

bool Install(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (g_installed) return false;
    static_assert(sizeof(void*) == 4, "the stubs are x86");
    g_device = device;
    g_queue  = queue;
    ComPtr<ID3D12CommandAllocator>    allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) return false;
    void* const* const open = *reinterpret_cast<void***>(list.Get());
    list->Close();
    g_table = *reinterpret_cast<void***>(list.Get());
    if (open != g_table) { BDX_WARN("Splice: open and closed lists have different tables, not used"); return false; }
    g_slots = CountSlots(list.Get());

    static void* stubs[kMaxSlots] = {};
    for (UINT s = 0; s < g_slots; ++s) g_original[s] = g_table[s];
    if (!WriteStubs(stubs, g_slots)) return false;
    static const struct { UINT slot; void* hook; } kHooks[] = {
        {kReset, reinterpret_cast<void*>(&HookReset)}, {kClearState, reinterpret_cast<void*>(&HookClearState)},
        {kDraw, reinterpret_cast<void*>(&HookDraw)}, {kDrawIndexed, reinterpret_cast<void*>(&HookDrawIndexed)},
        {kCopyTexture, reinterpret_cast<void*>(&HookCopyTexture)}, {kCopyResource, reinterpret_cast<void*>(&HookCopyResource)},
        {kResolve, reinterpret_cast<void*>(&HookResolve)}, {kTopology, reinterpret_cast<void*>(&HookTopology)},
        {kViewports, reinterpret_cast<void*>(&HookViewports)}, {kScissors, reinterpret_cast<void*>(&HookScissors)},
        {kBlendFactor, reinterpret_cast<void*>(&HookBlendFactor)}, {kStencilRef, reinterpret_cast<void*>(&HookStencilRef)},
        {kPipeline, reinterpret_cast<void*>(&HookPipeline)}, {kBarrier, reinterpret_cast<void*>(&HookBarrier)},
        {kHeaps, reinterpret_cast<void*>(&HookHeaps)}, {kComputeSignature, reinterpret_cast<void*>(&HookComputeSignature)},
        {kSignature, reinterpret_cast<void*>(&HookSignature)}, {kTable, reinterpret_cast<void*>(&HookTable)},
        {kConstant, reinterpret_cast<void*>(&HookConstant)}, {kConstants, reinterpret_cast<void*>(&HookConstants)},
        {kCbv, reinterpret_cast<void*>(&HookRootBuffer<kCbv, RootParameter::kBufferCbv>)},
        {kSrv, reinterpret_cast<void*>(&HookRootBuffer<kSrv, RootParameter::kBufferSrv>)},
        {kUav, reinterpret_cast<void*>(&HookRootBuffer<kUav, RootParameter::kBufferUav>)},
        {kIndexBuffer, reinterpret_cast<void*>(&HookIndexBuffer)}, {kVertexBuffers, reinterpret_cast<void*>(&HookVertexBuffers)},
        {kStreamOut, reinterpret_cast<void*>(&HookStreamOut)}, {kTargets, reinterpret_cast<void*>(&HookTargets)},
        {kBeginQuery, reinterpret_cast<void*>(&HookBeginQuery)}, {kEndQuery, reinterpret_cast<void*>(&HookEndQuery)},
        {kPredication, reinterpret_cast<void*>(&HookPredication)}, {kDepthBounds, reinterpret_cast<void*>(&HookDepthBounds)},
        {kSamplePositions, reinterpret_cast<void*>(&HookSamplePositions)}, {kBeginPass, reinterpret_cast<void*>(&HookBeginPass)},
        {kNewBarrier, reinterpret_cast<void*>(&HookNewBarrier)}, {kTwoStencilRefs, reinterpret_cast<void*>(&HookTwoStencilRefs)},
        {kDepthBias, reinterpret_cast<void*>(&HookDepthBias)}, {kStripCut, reinterpret_cast<void*>(&HookStripCut)}};
    for (const auto& h : kHooks) if (h.slot < g_slots) stubs[h.slot] = h.hook;

    if (!KeepResident(device)) { BDX_WARN("Splice: memory cannot be kept resident, not used"); return false; }

    void** const queueTable = *reinterpret_cast<void***>(queue);
    g_originalExecute = queueTable[10];
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&HookExecute), &self);
    bool ok = Patch(&queueTable[10], reinterpret_cast<void*>(&HookExecute));
    for (UINT s = kClose; s < g_slots && ok; ++s) ok = Patch(&g_table[s], stubs[s]);
    if (!ok) {
        for (UINT s = kClose; s < g_slots; ++s) Patch(&g_table[s], g_original[s]);
        Patch(&queueTable[10], g_originalExecute);
        BDX_WARN("Splice: the D3D12 tables cannot be patched, not used");
        return false;
    }
    g_installed = true;
    BDX_INFO("Splice: installed (%u list methods)", g_slots);
    return true;
}

ID3D12Resource* Pin(IDirect3DResource9* resource)
{
    if (!g_installed || !resource) return nullptr;
    PinTag* tag = nullptr;
    DWORD   size = sizeof(tag);
    if (SUCCEEDED(resource->GetPrivateData(kPinGuid, &tag, &size)) && tag) {
        ID3D12Resource* const r = tag->resource.Get();
        tag->Release();
        return r;
    }
    UINT index = 0;
    while (index < std::size(g_watched) && g_watched[index].resource) ++index;
    if (index == std::size(g_watched)) return nullptr;
    // The one full stop, once per resource: it also leaves the resource in a known state.
    D3D12Context& ctx = D3D12Context::Get();
    ComPtr<ID3D12Resource> r;
    if (FAILED(ctx.Unwrap(resource, &r))) return nullptr;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    ID3D12Resource* pinned = nullptr;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.MipLevels == 1 && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1) {
        tag = new PinTag(r.Get(), index);
        g_watched[index].state[0] = g_watched[index].state[1] = D3D12_RESOURCE_STATE_COMMON;
        g_watched[index].resource = r.Get();
        if (SUCCEEDED(resource->SetPrivateData(kPinGuid, tag, sizeof(IUnknown*), D3DSPD_IUNKNOWN))) pinned = r.Get();
        tag->Release();
    }
    ctx.Return(resource);
    return pinned;
}

ID3D12GraphicsCommandList* Begin()
{
    List* const l = g_installed ? Take() : nullptr;
    return l ? l->list.Get() : nullptr;
}
void Discard(ID3D12GraphicsCommandList* list)
{
    if (!list) return;
    list->Close();
    Submitted(list, 0);
}

bool Ready(IDirect3DDevice9* device, IDirect3DSurface9* at)
{
    if (!g_installed) return false;
    // Presenting through D3D9 makes the worker catch up. A job left over from an earlier frame means that one was never presented.
    // When a job presents, the worker may be behind; the presenter waits for it, and settles if a marker never comes.
    const uint32_t served = g_served;
    if (served != g_posted && g_jobs[served % std::size(g_jobs)].frame + (g_showing ? 3 : 0) < ExtensionManager::Get().GetFrameIndex()) Settle();
    if (g_off) {
        if (!g_logged) {
            g_logged = true;
            BDX_ERROR("Splice: given up (%s), back to unwrapping", kRefusalNames[g_refusal]);
        }
        return false;
    }
    if (g_refusals != g_reported) {
        g_reported = g_refusals;
        BDX_WARN("Splice: a frame could not be spliced: %s", kRefusalNames[g_refusal]);
    }
    StopIfQuiet();
    if (g_good >= 3) return MarkerFor(device, at) != nullptr;
    // An empty job, on a frame that takes the old way, shows that markers arrive and lists can be continued.
    PostJob(device, at, SpliceJob{}, true);
    return false;
}

bool Post(IDirect3DDevice9* device, IDirect3DSurface9* at, const SpliceJob& job)
{
    if (job.before && FAILED(job.before->Close())) { Submitted(job.before, 0); Discard(job.after); return false; }
    if (job.after && FAILED(job.after->Close())) { Submitted(job.before, 0); Submitted(job.after, 0); return false; }
    const uint32_t before = g_posted;
    if (PostJob(device, at, job, false)) return true;
    if (g_posted == before) { Submitted(job.before, 0); Submitted(job.after, 0); }
    return false;
}

void Showing(bool on) { g_showing = on; }

// False: nothing was issued, or it came to nothing and submitted(false) was called.
bool PostShow(IDirect3DDevice9* device, IDirect3DSurface9* at, const ShowJob& show)
{
    SpliceJob job;
    job.done      = show.done;
    job.doneValue = show.doneValue;
    job.keepNext  = true;
    return PostJob(device, at, job, false, show);
}

// Makes the worker finish, as unwrapping does, and lets go of whatever waits for a marker that did not come.
void Settle()
{
    if (!g_installed || g_posted == g_served) return;
    Stop();
    while (g_served != g_posted) {
        FinishWithout(g_jobs[g_served % std::size(g_jobs)]);
        ++g_served;
        g_good = 0;
        g_refusal = kLost;
        g_off = true;
    }
}

void DeviceLost()
{
    if (!g_installed) return;
    Settle();
    for (Marker& m : g_markers) m = Marker{};
    g_current = nullptr;
    g_good = 0;
}

void Shutdown()
{
    if (!g_installed) return;
    g_off = true;
    AcquireSRWLockExclusive(&g_poolLock);
    g_pool.clear();
    ReleaseSRWLockExclusive(&g_poolLock);
}

}
