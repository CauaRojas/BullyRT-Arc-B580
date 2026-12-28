#include "HeapPool.h"
#include "HeapSlots.h"
#include "D3D12Context.h"
#include "DeviceRemoved.h"
#include "MemoryGuard.h"
#include "Splice.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <intrin.h>
#include <memory>
#include <unordered_map>

namespace bdx12::heappool {
namespace {

enum : UINT { kSlotCommitted = 27, kSlotMakeResident = 34, kSlotEvict = 35, kSlotEnqueueResident = 50 };
using PFN_Committed = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_Residency = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*);
using PFN_Enqueue   = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable* const*, ID3D12Fence*, UINT64);

constexpr UINT64 kUnit = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
constexpr uint32_t kVideoHeap = (64u << 20) / kUnit, kUploadHeap = (16u << 20) / kUnit, kUploadMost = (48u << 20) / kUnit;
constexpr uint32_t kSerious = 32;   // places asked for until heaps of this sort are made ahead: some sorts are hardly used
constexpr uint32_t kSettle = 4;     // frames between the runtime's last reference and our barrier
constexpr size_t   kLookedAt = 512;  // resources asked per frame whether the runtime still has them
constexpr ULONGLONG kAddressRoom = 600ull << 20;  // upload heaps are mapped, and the game is a 32-bit program

struct Heap {
    ComPtr<ID3D12Heap> heap;
    HeapSlots          slots;
    std::atomic<UINT64> address{0};  // of a heap for buffers, once something was in it
    Heap(ComPtr<ID3D12Heap> h, uint32_t size) : heap(std::move(h)), slots(size) {}
};
// Heaps of one sort: what may be placed in one may be placed in all of them. Heaps stay until the process ends.
struct Kind {
    D3D12_HEAP_PROPERTIES              properties = {};
    bool                               buffers = false;
    bool                               full = false;  // no more heaps
    uint32_t                           asked = 0;
    std::vector<std::unique_ptr<Heap>> heaps;
    bool     Upload() const { return properties.Type == D3D12_HEAP_TYPE_UPLOAD; }
    uint32_t HeapSize() const { return Upload() ? kUploadHeap : kVideoHeap; }
};
struct Place { Heap* heap; uint32_t at, count; };
// A placed resource. We keep a reference of our own, so D3D12 cannot destroy it, and nobody can be given its place or its
// address, before we say so. When ours is the only one left, nobody can get at it any more.
struct Tenant {
    ID3D12Resource* resource;
    const void*     names[2];  // the pointers the residency calls may name it by
    Place           place;
};
// Tenants that left together. The way out: the runtime lets go; some frames for a list it may not have submitted yet; our
// barrier goes on the queue; the GPU has passed it. Only then is the resource destroyed and the place free.
struct Leaving {
    std::vector<Tenant> tenants;
    uint32_t            frame = 0, posted = 0;
    uint64_t            fence = 0;  // 0: no barrier yet
};

enum Why { kServed, kNoRoom, kTarget, kShared, kLarge, kOther, kNotAsked, kWhys };
constexpr const char* kWhyNames[kWhys] = {"placed", "no room yet", "render targets", "shared or special heaps", "large", "others", "kinds left out"};

struct Timed {
    uint32_t n = 0;
    double   ms = 0, max = 0;
    uint64_t kb = 0;
    void Add(double t, uint64_t bytes) { ++n; ms += t; max = std::max(max, t); kb += bytes >> 10; }
};

struct State {
    ID3D12Device*         device = nullptr;
    std::atomic<ID3D12Device*> alias{nullptr};
    PFN_Committed         committed = nullptr;
    PFN_Residency         makeResident = nullptr, evict = nullptr;
    PFN_Enqueue           enqueue = nullptr;
    std::atomic<uintptr_t> callerBegin{0}, callerEnd{0};  // d3d9on12.dll
    uint32_t              most = 0;       // units of video memory
    uint32_t              ahead = 0;      // units per sort
    int                   allowed = 3;    // HeapPoolKinds
    bool                  reuse = true;
    std::atomic<bool>     off{false};     // nothing new is placed; what is placed is still looked after
    double                toMs = 0;

    std::mutex            mutex;          // never held during a call to D3D12
    std::vector<std::unique_ptr<Kind>> kinds;
    std::unordered_map<const void*, Heap*> placed;
    std::vector<Tenant>   arrived;        // placed since the last frame
    std::vector<Tenant>   leftOver;       // nobody uses them, the GPU included: for the maker to destroy
    uint64_t              reused = 0;     // places given back
    std::vector<Tenant>   living;         // Frame() only, these three
    size_t                next = 0;
    std::deque<Leaving>   leaving;
    std::atomic<uint32_t> livingCount{0}, leavingCount{0};
    uint32_t              videoUnits = 0, uploadUnits = 0;
    uint32_t              failures = 0;
    uint64_t              count[kWhys] = {}, kilobytes[kWhys] = {};
    Timed                 frameMade, framePlaced, frameResident, allMade, allPlaced;

    HANDLE                stop = nullptr, work = nullptr, thread = nullptr;
    FILE*                 csv = nullptr;
    uint32_t              frames = 0;
};
State* g_s = nullptr;

long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

bool Ours(State& s, ID3D12Device* device)
{
    if (device == s.device || device == s.alias.load(std::memory_order_relaxed)) return true;
    ComPtr<IUnknown> a, b;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&a))) || FAILED(s.device->QueryInterface(IID_PPV_ARGS(&b))) || a != b) return false;
    s.alias = device;
    return true;
}

bool FromRuntime(State& s, void* caller)
{
    if (!s.callerEnd) {
        const HMODULE module = GetModuleHandleW(L"d3d9on12.dll");
        if (!module) return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        s.callerBegin = base;
        s.callerEnd   = base + nt->OptionalHeader.SizeOfImage;
    }
    const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
    return at >= s.callerBegin && at < s.callerEnd;
}

// ID3D12Device::CreateCommittedResource can only be served from a heap when nobody can tell the difference.
Why Judge(const D3D12_HEAP_PROPERTIES& p, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC& d, const D3D12_CLEAR_VALUE* clear)
{
    constexpr UINT harmless = D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    if ((flags & ~harmless) || p.CreationNodeMask > 1 || p.VisibleNodeMask > 1) return kShared;
    const bool video  = p.Type == D3D12_HEAP_TYPE_DEFAULT || (p.Type == D3D12_HEAP_TYPE_CUSTOM && p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
    const bool upload = p.Type == D3D12_HEAP_TYPE_UPLOAD && d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (!video && !upload) return kShared;
    if (clear || (d.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) return kTarget;
    if (d.SampleDesc.Count != 1 || (d.Alignment != 0 && d.Alignment != kUnit)) return kOther;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) return kOther;
    return kServed;
}

Kind* KindFor(State& s, const D3D12_HEAP_PROPERTIES& p, bool buffers)
{
    for (const auto& k : s.kinds)
        if (k->buffers == buffers && k->properties.Type == p.Type && k->properties.CPUPageProperty == p.CPUPageProperty && k->properties.MemoryPoolPreference == p.MemoryPoolPreference) return k.get();
    s.kinds.push_back(std::make_unique<Kind>());
    s.kinds.back()->properties = p;
    s.kinds.back()->buffers    = buffers;
    return s.kinds.back().get();
}

// Under the mutex. Another heap is made as soon as less than half of one is left, or before that with HeapPoolAhead.
bool WantsHeap(const State& s, const Kind& k)
{
    if (k.full || (k.Upload() ? s.uploadUnits + kUploadHeap > kUploadMost : s.videoUnits + kVideoHeap > s.most)) return false;
    if (!k.Upload() && k.asked >= kSerious && k.heaps.size() * kVideoHeap < s.ahead) return true;
    uint32_t left = 0;
    for (const auto& h : k.heaps) left += h->slots.Free();
    return left < k.HeapSize() / 2;
}

bool Reserve(State& s, const D3D12_HEAP_PROPERTIES& p, bool buffers, uint32_t count, Place* place)
{
    std::lock_guard<std::mutex> lock(s.mutex);
    Kind* const k = KindFor(s, p, buffers);
    ++k->asked;
    bool found = false;
    for (const auto& h : k->heaps) {
        const auto at = h->slots.Take(count);
        if (!at) continue;
        *place = {h.get(), *at, count};
        found  = true;
        break;
    }
    if (WantsHeap(s, *k)) SetEvent(s.work);
    return found;
}

HRESULT Put(State& s, const Place& place, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, REFIID iid, void** out)
{
    ComPtr<ID3D12Resource> resource;
    HRESULT hr = s.device->CreatePlacedResource(place.heap->heap.Get(), place.at * kUnit, &desc, state, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr)) {
        std::lock_guard<std::mutex> lock(s.mutex);
        place.heap->slots.Give(place.at, place.count);  // nothing was ever there
        return hr;
    }
    ComPtr<ID3D12Pageable> pageable;
    hr = resource.As(&pageable);
    void* asked = nullptr;
    if (SUCCEEDED(hr)) hr = resource->QueryInterface(iid, &asked);
    if (FAILED(hr)) {
        pageable.Reset();
        resource.Reset();  // before its place is given back; no list has ever seen it
        std::lock_guard<std::mutex> lock(s.mutex);
        place.heap->slots.Give(place.at, place.count);
        return hr;
    }
    if (removed::Tracing()) resource->SetName(desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? L"placed buffer" : L"placed texture");
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !place.heap->address) place.heap->address = resource->GetGPUVirtualAddress() - place.at * kUnit;
    const Tenant tenant = {resource.Get(), {resource.Get(), pageable.Get()}, place};
    std::lock_guard<std::mutex> lock(s.mutex);
    for (const void* name : tenant.names) s.placed[name] = place.heap;
    s.arrived.push_back(tenant);
    resource.Detach();  // the reference is the tenant's now
    *out = asked;
    return S_OK;
}

int KindBit(const D3D12_HEAP_PROPERTIES& p, const D3D12_RESOURCE_DESC& d)
{
    return p.Type == D3D12_HEAP_TYPE_UPLOAD ? 4 : d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 2 : 1;
}

HRESULT STDMETHODCALLTYPE HookCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* properties, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out)
{
    State& s = *g_s;
    if (!properties || !desc || !out || !FromRuntime(s, _ReturnAddress()) || !Ours(s, device)) return s.committed(device, properties, flags, desc, state, clear, iid, out);

    Why why = Judge(*properties, flags, *desc, clear);
    if (why == kServed && !(s.allowed & KindBit(*properties, *desc))) why = kNotAsked;
    uint64_t bytes = 0;
    if (why == kServed) {
        const D3D12_RESOURCE_ALLOCATION_INFO info = device->GetResourceAllocationInfo(0, 1, desc);
        bytes = info.SizeInBytes;
        const bool upload = properties->Type == D3D12_HEAP_TYPE_UPLOAD;
        if (bytes == 0 || bytes == UINT64_MAX || info.Alignment > kUnit) why = kOther;
        else if (bytes > (upload ? kUploadHeap : kVideoHeap) * kUnit / 4) why = kLarge;
        else {
            Place place = {};
            const uint32_t count = static_cast<uint32_t>((bytes + kUnit - 1) / kUnit);
            if (s.off || !s.most || removed::Lost() || !Reserve(s, *properties, desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, count, &place)) why = kNoRoom;
            else {
                const long long start = Now();
                const HRESULT hr = Put(s, place, *desc, state, iid, out);
                const double ms = (Now() - start) * s.toMs;
                std::lock_guard<std::mutex> lock(s.mutex);
                if (SUCCEEDED(hr)) {
                    s.framePlaced.Add(ms, bytes);
                    s.allPlaced.Add(ms, bytes);
                    ++s.count[kServed];
                    s.kilobytes[kServed] += bytes >> 10;
                    return hr;
                }
                why = kOther;
                if (++s.failures == 3) s.off = true;
                if (s.failures <= 3) BDX_WARN("Heap pool: a resource could not be placed: %s%s", HResultName(hr), s.off ? " - switched off" : "");
            }
        }
    }
    const long long start = Now();
    const memoryguard::Relay relay;
    const HRESULT hr = s.committed(device, properties, flags, desc, state, clear, iid, out);
    if (FAILED(hr)) removed::Failed("CreateCommittedResource", hr);
    const double ms = (Now() - start) * s.toMs;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.frameMade.Add(ms, bytes);
    s.allMade.Add(ms, bytes);
    ++s.count[why];
    s.kilobytes[why] += bytes >> 10;
    return hr;
}

// The runtime keeps count of what is resident. A placed resource has no residency of its own, its heap has, and our heaps
// always stay: those entries are left out.
struct Others {
    std::vector<ID3D12Pageable*> list;
    ID3D12Pageable* heap = nullptr;  // of one that was left out
};
bool Sort(State& s, UINT n, ID3D12Pageable* const* objects, Others* others)
{
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.placed.empty()) return false;
    for (UINT i = 0; i < n; ++i) {
        const auto it = s.placed.find(objects[i]);
        if (it != s.placed.end()) others->heap = it->second->heap.Get();
        else others->list.push_back(objects[i]);
    }
    return others->heap != nullptr;
}
template <typename Call>
HRESULT Residency(State& s, Call call)
{
    const long long start = Now();
    const HRESULT hr = call();
    const double ms = (Now() - start) * s.toMs;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.frameResident.Add(ms, 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookMakeResident(ID3D12Device* device, UINT n, ID3D12Pageable* const* objects)
{
    State& s = *g_s;
    Others o;
    if (!objects || !Sort(s, n, objects, &o)) return Residency(s, [&] { return s.makeResident(device, n, objects); });
    if (o.list.empty()) return S_OK;
    return Residency(s, [&] { return s.makeResident(device, static_cast<UINT>(o.list.size()), o.list.data()); });
}
HRESULT STDMETHODCALLTYPE HookEvict(ID3D12Device* device, UINT n, ID3D12Pageable* const* objects)
{
    State& s = *g_s;
    Others o;
    if (!objects || !Sort(s, n, objects, &o)) return Residency(s, [&] { return s.evict(device, n, objects); });
    if (o.list.empty()) return S_OK;
    return Residency(s, [&] { return s.evict(device, static_cast<UINT>(o.list.size()), o.list.data()); });
}
HRESULT STDMETHODCALLTYPE HookEnqueue(ID3D12Device* device, D3D12_RESIDENCY_FLAGS flags, UINT n, ID3D12Pageable* const* objects, ID3D12Fence* fence, UINT64 value)
{
    State& s = *g_s;
    Others o;
    if (!objects || !Sort(s, n, objects, &o)) return Residency(s, [&] { return s.enqueue(device, flags, n, objects, fence, value); });
    // The fence must still be signalled, and behind the calls before this one: so a call is made in any case, for a heap
    // that is resident already. Its count only grows, which is what we want of it.
    if (o.list.empty()) o.list.push_back(o.heap);
    return Residency(s, [&] { return s.enqueue(device, flags, static_cast<UINT>(o.list.size()), o.list.data(), fence, value); });
}

bool MakeHeap(State& s, Kind& k)
{
    if (k.Upload()) {
        MEMORYSTATUSEX m = {sizeof(m)};
        if (!GlobalMemoryStatusEx(&m) || m.ullAvailVirtual < kAddressRoom) {
            BDX_WARN("Heap pool: %llu MB of address space left, no more upload heaps", m.ullAvailVirtual >> 20);
            return false;
        }
    }
    D3D12_HEAP_DESC d = {};
    d.SizeInBytes = k.HeapSize() * kUnit;
    d.Properties  = k.properties;
    d.Alignment   = kUnit;
    d.Flags       = k.buffers ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    ComPtr<ID3D12Heap> heap;
    const long long start = Now();
    const HRESULT hr = s.device->CreateHeap(&d, IID_PPV_ARGS(&heap));
    if (FAILED(hr)) {
        BDX_WARN("Heap pool: no further heap: %s", HResultName(hr));
        removed::Failed("CreateHeap", hr);
        return false;
    }
    const double ms = (Now() - start) * s.toMs;
    if (removed::Tracing()) heap->SetName(k.Upload() ? L"pool heap for uploads" : k.buffers ? L"pool heap for buffers" : L"pool heap for textures");
    std::lock_guard<std::mutex> lock(s.mutex);
    k.heaps.push_back(std::make_unique<Heap>(heap, k.HeapSize()));
    (k.Upload() ? s.uploadUnits : s.videoUnits) += k.HeapSize();
    BDX_INFO("Heap pool: heap %zu for %s, %u MB, made in %.1f ms", k.heaps.size(), k.Upload() ? "uploads" : k.buffers ? "buffers" : "textures", static_cast<UINT>(d.SizeInBytes >> 20), ms);
    return true;
}

// Destroying is a call into the driver, so the thread that draws does not do it.
void Bury(State& s, const std::vector<Tenant>& tenants)
{
    for (const Tenant& t : tenants) {
        t.resource->Release();
        if (!s.reuse) continue;
        std::lock_guard<std::mutex> lock(s.mutex);
        t.place.heap->slots.Give(t.place.at, t.place.count);
        ++s.reused;
    }
}

DWORD WINAPI Maker(void* self)
{
    State& s = *static_cast<State*>(self);
    const HANDLE events[] = {s.stop, s.work};
    for (;;) {
        Kind* next = nullptr;
        std::vector<Tenant> left;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            left.swap(s.leftOver);
        }
        Bury(s, left);
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            for (const auto& k : s.kinds) if (WantsHeap(s, *k)) { next = k.get(); break; }
        }
        if (WaitForMultipleObjects(2, events, FALSE, next ? 0 : INFINITE) == WAIT_OBJECT_0) return 0;
        if (!next || MakeHeap(s, *next)) continue;
        std::lock_guard<std::mutex> lock(s.mutex);
        next->full = true;
    }
}

// Returns the fence value behind it, 0: not submitted.
uint64_t AliasingBarrier()
{
    D3D12Context& context = D3D12Context::Get();
    ID3D12GraphicsCommandList* const list = context.BeginCommandList("heap pool");
    if (!list) return 0;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;  // any resource to any other
    list->ResourceBarrier(1, &barrier);
    return context.Execute(list);
}
uint64_t Completed() { return D3D12Context::Get().CompletedValue(); }
uint64_t (*g_barrier)()   = &AliasingBarrier;
uint64_t (*g_completed)() = &Completed;

bool OnlyOurs(ID3D12Resource* resource)
{
    resource->AddRef();
    return resource->Release() == 1;
}

// Render thread. Looks at some of the living and moves on those that left.
void Retire(State& s)
{
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.living.insert(s.living.end(), s.arrived.begin(), s.arrived.end());
        s.arrived.clear();
    }
    Leaving now;
    for (size_t n = std::min(s.living.size(), std::max(kLookedAt, s.living.size() / 16)); n > 0 && !s.living.empty(); --n) {
        if (s.next >= s.living.size()) s.next = 0;
        if (!OnlyOurs(s.living[s.next].resource)) { ++s.next; continue; }
        now.tenants.push_back(s.living[s.next]);
        s.living[s.next] = s.living.back();
        s.living.pop_back();
    }
    if (!now.tenants.empty()) {
        now.frame  = s.frames;
        now.posted = splice::Posted();
        s.leavingCount += static_cast<uint32_t>(now.tenants.size());
        s.leaving.push_back(std::move(now));
    }
    s.livingCount = static_cast<uint32_t>(s.living.size());

    // One barrier for all that are due, and not one every frame.
    if (s.frames % 8 == 0) {
        uint64_t fence = 0;
        for (Leaving& l : s.leaving) {
            if (l.fence) continue;
            if (s.frames - l.frame < kSettle || !splice::Served(l.posted)) break;
            if (!fence && (fence = g_barrier()) == 0) break;
            l.fence = fence;
        }
    }
    const uint64_t done = g_completed();
    if (done == UINT64_MAX) return;  // the device is gone, and this says nothing about the GPU
    std::lock_guard<std::mutex> lock(s.mutex);
    bool any = false;
    while (!s.leaving.empty() && s.leaving.front().fence && s.leaving.front().fence <= done) {
        for (const Tenant& t : s.leaving.front().tenants) {
            for (const void* name : t.names) s.placed.erase(name);
            s.leftOver.push_back(t);
        }
        s.leavingCount -= static_cast<uint32_t>(s.leaving.front().tenants.size());
        s.leaving.pop_front();
        any = true;
    }
    if (any) SetEvent(s.work);
}

void Report(State& s)
{
    std::string line;
    char item[160];
    uint32_t heaps = 0, room = 0;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        for (int i = 0; i < kWhys; ++i) {
            if (!s.count[i]) continue;
            snprintf(item, sizeof(item), "%s%llu %s (%llu MB)", line.empty() ? "" : ", ", s.count[i], kWhyNames[i], s.kilobytes[i] >> 10);
            line += item;
        }
        snprintf(item, sizeof(item), "; placed in %.1f ms, longest %.2f; made by Direct3D in %.1f ms, longest %.2f", s.allPlaced.ms, s.allPlaced.max, s.allMade.ms, s.allMade.max);
        line += item;
        for (const auto& k : s.kinds) for (const auto& h : k->heaps) { ++heaps; room += h->slots.Free(); }
    }
    BDX_INFO("Heap pool: %s; %u heaps, %u MB, %u MB free", line.c_str(), heaps, static_cast<UINT>((s.videoUnits + s.uploadUnits) * kUnit >> 20), static_cast<UINT>(room * kUnit >> 20));
}

bool Patch(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    VirtualProtect(entry, sizeof(void*), old, &old);
    return true;
}

void Start(ID3D12Device* device, UINT megabytes, bool log)
{
    ComPtr<ID3D12Device3> version3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&version3))) || static_cast<ID3D12Device*>(version3.Get()) != device) {
        BDX_WARN("Heap pool: this device is of an unknown make, not used");
        return;
    }
    g_s = new State;
    State& s = *g_s;
    s.device = device;
    s.most   = static_cast<uint32_t>((static_cast<UINT64>(megabytes) << 20) / kUnit);
    s.allowed = GetConfig().GetInt("Renderer", "HeapPoolKinds", 3);
    s.ahead   = static_cast<uint32_t>((static_cast<UINT64>(std::clamp(GetConfig().GetInt("Renderer", "HeapPoolAhead", 0), 0, 2048)) << 20) / kUnit);
    s.reuse   = GetConfig().GetInt("Renderer", "HeapPoolReuse", 1) != 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s.toMs = 1000.0 / static_cast<double>(f.QuadPart);
    if (log) {
        if (_wfopen_s(&s.csv, (GameDirectory() + L"heappool.csv").c_str(), L"w") != 0) BDX_WARN("Heap pool: heappool.csv cannot be written");
        if (s.csv) fprintf(s.csv, "frame,made_n,made_ms,made_max,made_kb,placed_n,placed_ms,placed_max,placed_kb,residency_n,residency_ms,residency_max,qpc\n");
    }
    void** const table = *reinterpret_cast<void***>(device);
    s.committed    = reinterpret_cast<PFN_Committed>(table[kSlotCommitted]);
    s.makeResident = reinterpret_cast<PFN_Residency>(table[kSlotMakeResident]);
    s.evict        = reinterpret_cast<PFN_Residency>(table[kSlotEvict]);
    s.enqueue      = reinterpret_cast<PFN_Enqueue>(table[kSlotEnqueueResident]);
    // The three that leave our resources out come first: none may be placed without them.
    if (!Patch(&table[kSlotEnqueueResident], reinterpret_cast<void*>(&HookEnqueue)) || !Patch(&table[kSlotMakeResident], reinterpret_cast<void*>(&HookMakeResident)) ||
        !Patch(&table[kSlotEvict], reinterpret_cast<void*>(&HookEvict)) || !Patch(&table[kSlotCommitted], reinterpret_cast<void*>(&HookCommitted))) {
        s.off = true;
        BDX_ERROR("Heap pool: the device's table cannot be changed (error %lu), not used", GetLastError());
        return;
    }
    if (!s.most) return;
    s.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.work = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        // The first heaps are there before the first level loads.
        std::lock_guard<std::mutex> lock(s.mutex);
        D3D12_HEAP_PROPERTIES p = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        if (s.allowed & 1) KindFor(s, p, false);
        if (s.allowed & 2) KindFor(s, p, true);
        p.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (s.allowed & 4) KindFor(s, p, true);
    }
    s.thread = s.stop && s.work ? CreateThread(nullptr, 0, &Maker, &s, 0, nullptr) : nullptr;
    if (!s.thread) {
        s.off = true;
        BDX_ERROR("Heap pool: its thread could not be started (error %lu), not used", GetLastError());
        return;
    }
    BDX_INFO("Heap pool: D3D9On12's%s%s%s are placed in heaps made ahead, up to %u MB; places are %s", s.allowed & 1 ? " textures" : "", s.allowed & 2 ? " buffers" : "",
             s.allowed & 4 ? " upload blocks" : "", megabytes, s.reuse ? "used again when the GPU is done" : "never used again");
}

}

void Install(ID3D12Device* device)
{
    if (g_s || !device) return;
    const int megabytes = GetConfig().GetInt("Renderer", "HeapPool", 0);
    const bool log = GetConfig().GetInt("Renderer", "HeapPoolLog", 0) != 0;
    if (megabytes <= 0 && !log) return;
    Start(device, static_cast<UINT>(std::clamp(megabytes, 0, 4096)), log);
}

void Frame(uint64_t frame)
{
    if (!g_s) return;
    State& s = *g_s;
    ++s.frames;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.csv) {
            const Timed &m = s.frameMade, &p = s.framePlaced, &r = s.frameResident;
            fprintf(s.csv, "%llu,%u,%.3f,%.3f,%llu,%u,%.3f,%.3f,%llu,%u,%.3f,%.3f,%lld\n", frame, m.n, m.ms, m.max, m.kb, p.n, p.ms, p.max, p.kb, r.n, r.ms, r.max, Now());
            if (s.frames % 60 == 0) fflush(s.csv);
        }
        s.frameMade = s.framePlaced = s.frameResident = {};
    }
    if (s.thread && !removed::Lost()) Retire(s);
    if (s.frames % 1200 == 0) Report(s);
}

void Shutdown()
{
    if (!g_s) return;
    State& s = *g_s;
    s.off = true;  // the hooks stay, and so do the heaps: the runtime may still hold what is in them
    if (s.thread) {
        SetEvent(s.stop);
        WaitForSingleObject(s.thread, INFINITE);
        CloseHandle(s.thread);
        s.thread = nullptr;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.csv) fclose(s.csv);
    s.csv = nullptr;
}

std::string Describe(uint64_t address)
{
    if (!g_s) return "heap pool: off";
    State& s = *g_s;
    std::unique_lock<std::mutex> lock(s.mutex, std::defer_lock);
    for (int i = 0; i < 50 && !lock.try_lock(); ++i) Sleep(2);
    if (!lock.owns_lock()) return "heap pool: busy, no answer";
    char text[256];
    if (!address) {
        size_t heaps = 0;
        for (const auto& k : s.kinds) heaps += k->heaps.size();
        snprintf(text, sizeof(text), "heap pool: %llu placed so far, %zu heaps, %u in use, %u leaving, %llu places given back", s.count[kServed], heaps,
                 s.livingCount + static_cast<uint32_t>(s.arrived.size()), s.leavingCount.load(), s.reused);
        return text;
    }
    for (const auto& k : s.kinds)
        for (size_t i = 0; i < k->heaps.size(); ++i) {
            const uint64_t base = k->heaps[i]->address, size = k->HeapSize() * kUnit;
            if (!base || address < base || address - base >= size) continue;
            snprintf(text, sizeof(text), "heap pool: the address is in heap %zu for %s, %llu KB in", i + 1, k->Upload() ? "uploads" : "buffers", (address - base) >> 10);
            return text;
        }
    return "heap pool: the address is in none of its heaps for buffers (heaps for textures have no known address)";
}

}
