#include "MemoryGuard.h"
#include "Config.h"
#include "DeviceRemoved.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <intrin.h>
#include <memory>
#include <thread>
#include <unordered_map>

namespace bdx12::memoryguard {
namespace {

enum : UINT { kSlotCommitted = 27, kSlotMakeResident = 34, kSlotEvict = 35, kSlotEnqueueResident = 50 };
using PFN_Committed = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using PFN_Resident  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*);
using PFN_Evict     = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, ID3D12Pageable* const*);
using PFN_Enqueue   = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable* const*, ID3D12Fence*, UINT64);

constexpr uint32_t kWindow = 60, kBusy = 300;  // resources made within so many frames: a load. Walking stays below but for 4% of the frames
constexpr size_t   kBatch = 64;                 // resources mapped by one call
constexpr wchar_t  kName[] = L"9on12 #";

// What became of one resource; only with Dred.
struct History {
    uint32_t  serial = 0, frame = 0;
    bool      early = false;      // mapped when it was made
    long long made = 0, mapped = 0;  // mapped: when our thread was done with it
    uint32_t  asked = 0, askedFrame = 0, evicted = 0;
    long long askedAt = 0, readyAt = 0, evictedAt = 0;  // readyAt 0: not mapped yet when we went on
    uint64_t  value = 0;
};
struct Paging {
    uint32_t  frame, n;
    uint64_t  value;
    double    ms;     // that we waited, for our thread and for the fence
    double    call;   // that the call took
    uint32_t  behind; // resources that our thread had not mapped yet
    double    age;    // ms since our thread mapped something, when we went on; below 0: never
    bool      ready;  // mapped when we went on
    long long at;
};
struct Counts {
    uint32_t made = 0, early = 0, enqueued = 0, objects = 0, atOnce = 0, late = 0, evicted = 0, behind = 0;
    double   madeMs = 0, waitMs = 0, waitMax = 0;
    void Add(const Counts& c)
    {
        made += c.made; early += c.early; enqueued += c.enqueued; objects += c.objects; atOnce += c.atOnce; late += c.late; evicted += c.evicted; behind += c.behind;
        madeMs += c.madeMs; waitMs += c.waitMs; waitMax = std::max(waitMax, c.waitMax);
    }
};

// Made, and to be mapped by our thread. The reference keeps it, and its address, until then.
struct Fresh {
    ComPtr<ID3D12Pageable>   object;
    std::shared_ptr<History> history;
};

struct State {
    ComPtr<IDXGIAdapter3> adapter;
    ID3D12Device*  device = nullptr;
    PFN_Committed  committed = nullptr;
    PFN_Resident   resident = nullptr;
    PFN_Evict      evict = nullptr;
    PFN_Enqueue    enqueue = nullptr;
    int            waitMs = 0, waitLoadMs = 0, early = 0;
    bool           trace = false;
    double         toMs = 0;
    std::atomic<bool> off{false}, busy{false}, roomy{false};
    std::atomic<uint32_t> frames{0};

    std::mutex     waiting;  // one wait at a time: event and timer are shared
    HANDLE         reached = nullptr, timer = nullptr;

    // Our thread. First in, first out: whoever waits until `mapped` reaches what `queued` was has everything made before.
    std::mutex              ahead;  // never held during a call to D3D12
    std::condition_variable work, done;
    std::vector<Fresh>      fresh;
    uint64_t                queued = 0, mapped = 0;
    long long               mappedAt = 0;
    uint32_t                calls = 0;
    double                  callsMs = 0, callsMax = 0;
    bool                    stop = false;
    std::atomic<bool>       refused{false};  // a mapping failed: from now on D3D9On12 does it alone
    std::thread             mapper;

    std::mutex     mutex;    // never held during a call to D3D12
    std::unordered_map<const void*, std::shared_ptr<History>> byPointer;  // of a released one until its address is used again
    std::vector<std::shared_ptr<History>> bySerial;
    std::deque<Paging> pagings;
    Counts         now, all;
    uint32_t       made[kWindow] = {}, inWindow = 0;
    FILE*          csv = nullptr;
};
State* g_s = nullptr;

long long Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

thread_local int t_relay = 0;
bool FromRuntime(void* caller)
{
    if (t_relay) return true;
    static std::atomic<uintptr_t> begin{0}, end{0};
    if (!end) {
        const HMODULE module = GetModuleHandleW(L"d3d9on12.dll");
        if (!module) return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        begin = base;
        end   = base + nt->OptionalHeader.SizeOfImage;
    }
    const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
    return at >= begin && at < end;
}
bool Roomy(State& s)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO v = {};
    return s.adapter && SUCCEEDED(s.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &v)) && v.CurrentUsage < v.Budget / 2;
}
bool (*g_fromRuntime)(void*) = &FromRuntime;
bool (*g_roomy)(State&)      = &Roomy;

std::shared_ptr<History> Remember(State& s, IUnknown* made, const D3D12_RESOURCE_DESC& desc, const D3D12_HEAP_PROPERTIES& heap, bool early)
{
    ComPtr<ID3D12Resource> resource;
    ComPtr<ID3D12Pageable> pageable;
    if (FAILED(made->QueryInterface(IID_PPV_ARGS(&resource))) || FAILED(resource.As(&pageable))) return nullptr;
    const auto h = std::make_shared<History>();
    h->frame = s.frames;
    h->early = early;
    h->made  = Now();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        h->serial = static_cast<uint32_t>(s.bySerial.size());
        s.bySerial.push_back(h);
        s.byPointer[resource.Get()] = s.byPointer[pageable.Get()] = h;
    }
    wchar_t name[128];
    swprintf_s(name, L"%s%u %s heap %u, %llux%u, format %u, %u levels, flags %u", kName, h->serial, desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? L"buffer" : L"texture",
               static_cast<UINT>(heap.Type), desc.Width, desc.Height, static_cast<UINT>(desc.Format), desc.MipLevels, static_cast<UINT>(desc.Flags));
    resource->SetName(name);
    return h;
}

// Our thread. MakeResident comes back when all of them are mapped.
void Mapper(State& s)
{
    std::unique_lock<std::mutex> lock(s.ahead);
    for (;;) {
        s.work.wait(lock, [&] { return s.stop || !s.fresh.empty(); });
        if (s.fresh.empty()) return;
        std::vector<Fresh> batch;
        const size_t n = std::min(kBatch, s.fresh.size());
        batch.assign(std::make_move_iterator(s.fresh.begin()), std::make_move_iterator(s.fresh.begin() + n));
        s.fresh.erase(s.fresh.begin(), s.fresh.begin() + n);
        const bool skip = s.stop || s.refused || removed::Lost();
        lock.unlock();
        ID3D12Pageable* objects[kBatch];
        for (size_t i = 0; i < n; ++i) objects[i] = batch[i].object.Get();
        const long long start = Now();
        const HRESULT hr = skip ? S_FALSE : s.resident(s.device, static_cast<UINT>(n), objects);
        const long long end = Now();
        if (FAILED(hr)) {
            s.refused = true;
            BDX_WARN("Memory guard: %zu resources could not be mapped ahead: %s; from now on it is left to D3D9On12", n, HResultName(hr));
            removed::Failed("MakeResident", hr);
        }
        if (hr == S_OK && s.trace) {
            std::lock_guard<std::mutex> histories(s.mutex);
            for (const Fresh& f : batch) if (f.history) f.history->mapped = end;
        }
        batch.clear();  // may be the last reference: a call to D3D12
        lock.lock();
        s.mapped += n;
        if (hr == S_OK) {
            s.mappedAt = end;
            const double ms = (end - start) * s.toMs;
            ++s.calls;
            s.callsMs += ms;
            s.callsMax = std::max(s.callsMax, ms);
        }
        s.done.notify_all();
    }
}
bool MapAhead(State& s, IUnknown* made, std::shared_ptr<History> history)
{
    Fresh f;
    if (FAILED(made->QueryInterface(IID_PPV_ARGS(&f.object)))) return false;
    f.history = std::move(history);
    {
        std::lock_guard<std::mutex> lock(s.ahead);
        if (s.stop) return false;
        s.fresh.push_back(std::move(f));
        ++s.queued;
    }
    s.work.notify_one();
    return true;
}
// Until all that was made before this call is mapped or the time is over. Returns how many were not when it began.
uint32_t CatchUp(State& s, int ms)
{
    std::unique_lock<std::mutex> lock(s.ahead);
    const uint64_t all = s.queued;
    const uint32_t behind = all > s.mapped ? static_cast<uint32_t>(all - s.mapped) : 0;
    if (behind && ms > 0) s.done.wait_for(lock, std::chrono::milliseconds(ms), [&] { return s.mapped >= all; });
    return behind;
}

HRESULT STDMETHODCALLTYPE HookCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* properties, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out)
{
    State& s = *g_s;
    if (!g_fromRuntime(_ReturnAddress())) return s.committed(device, properties, flags, desc, state, clear, iid, out);
    {
        // Counted before, so that a load that is one long frame is seen from its 300th resource on and not when it is over.
        std::lock_guard<std::mutex> lock(s.mutex);
        ++s.now.made;
        if (s.inWindow + s.now.made >= kBusy) s.busy = true;
    }
    const bool wanted = (flags & D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT) && s.roomy && !s.off;
    const bool early  = wanted && (s.early == 2 || (s.early == 1 && s.busy));
    const long long start = Now();
    HRESULT hr = E_FAIL;
    if (early) hr = s.committed(device, properties, flags & ~D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT, desc, state, clear, iid, out);
    bool mapped = SUCCEEDED(hr);
    if (!mapped) hr = s.committed(device, properties, flags, desc, state, clear, iid, out);  // memory that is short is the runtime's to deal with
    const double ms = (Now() - start) * s.toMs;
    if (FAILED(hr)) removed::Failed("CreateCommittedResource", hr);
    else if (out && *out) {
        IUnknown* const made = static_cast<IUnknown*>(*out);
        std::shared_ptr<History> history;
        if (s.trace && properties && desc) history = Remember(s, made, *desc, *properties, mapped);
        if (wanted && s.early == 3 && !s.refused) mapped = MapAhead(s, made, std::move(history));
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    s.now.early += mapped;
    s.now.madeMs += ms;
    return hr;
}

// Until the fence is there or the time is over. True: it is there.
bool WaitFor(State& s, ID3D12Fence* fence, UINT64 value, int ms)
{
    std::lock_guard<std::mutex> lock(s.waiting);
    LARGE_INTEGER due;
    due.QuadPart = -10000ll * ms;
    if (!SetWaitableTimer(s.timer, &due, 0, nullptr, nullptr, FALSE)) return false;
    if (SUCCEEDED(fence->SetEventOnCompletion(value, s.reached))) {
        const HANDLE events[] = {s.reached, s.timer};
        // The event may still come from a wait that gave up: only the fence itself counts.
        while (fence->GetCompletedValue() < value)
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) break;
    }
    CancelWaitableTimer(s.timer);
    return fence->GetCompletedValue() >= value;
}

HRESULT STDMETHODCALLTYPE HookEnqueue(ID3D12Device* device, D3D12_RESIDENCY_FLAGS flags, UINT n, ID3D12Pageable* const* objects, ID3D12Fence* fence, UINT64 value)
{
    State& s = *g_s;
    const int  ms    = s.off || removed::Lost() ? 0 : s.busy ? s.waitLoadMs : s.waitMs;
    const long long before = Now();
    const uint32_t behind = CatchUp(s, ms);  // first, so that the call finds them mapped
    const long long call = Now();
    const HRESULT hr = s.enqueue(device, flags, n, objects, fence, value);
    if (FAILED(hr)) removed::Failed("EnqueueMakeResident", hr);
    if (FAILED(hr) || !fence) return hr;
    const long long start = Now();
    const bool atOnce = fence->GetCompletedValue() >= value;
    const bool ready  = atOnce || (ms > 0 && WaitFor(s, fence, value, ms));
    const long long end = Now();
    const double waited = (end - start + call - before) * s.toMs;
    double age = -1;
    {
        std::lock_guard<std::mutex> lock(s.ahead);
        if (s.mappedAt) age = (end - s.mappedAt) * s.toMs;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    ++s.now.enqueued;
    s.now.objects += n;
    s.now.behind += behind;
    s.now.atOnce += atOnce;
    s.now.late += !ready;
    s.now.waitMs += waited;
    s.now.waitMax = std::max(s.now.waitMax, waited);
    s.pagings.push_back({s.frames, n, value, waited, (start - call) * s.toMs, behind, age, ready, end});
    if (s.pagings.size() > 24) s.pagings.pop_front();
    for (UINT i = 0; s.trace && objects && i < n; ++i) {
        const auto it = s.byPointer.find(objects[i]);
        if (it == s.byPointer.end()) continue;
        History& h = *it->second;
        ++h.asked;
        h.askedFrame = s.frames;
        h.askedAt    = start;
        h.readyAt    = ready ? end : 0;
        h.value      = value;
    }
    return hr;
}

// Only looks on.
HRESULT STDMETHODCALLTYPE HookEvict(ID3D12Device* device, UINT n, ID3D12Pageable* const* objects)
{
    State& s = *g_s;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.now.evicted += n;
        for (UINT i = 0; s.trace && objects && i < n; ++i) {
            const auto it = s.byPointer.find(objects[i]);
            if (it == s.byPointer.end()) continue;
            ++it->second->evicted;
            it->second->evictedAt = Now();
        }
    }
    return s.evict(device, n, objects);
}

std::string Summary(const Counts& c)
{
    char text[400];
    snprintf(text, sizeof(text), "%u made in %.1f ms, %u of them mapped early; mapping asked for %u times, %u resources: %u times ready at once, %u times not ready when we went on; "
             "waited %.1f ms, longest %.2f; %u evicted; our thread was behind by %u", c.made, c.madeMs, c.early, c.enqueued, c.objects, c.atOnce, c.late, c.waitMs, c.waitMax, c.evicted, c.behind);
    return text;
}

bool Patch(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    VirtualProtect(entry, sizeof(void*), old, &old);
    return true;
}

struct Settings { int wait, waitLoad, early; bool log; };

void Start(ID3D12Device* device, const Settings& want)
{
    ComPtr<ID3D12Device3> version3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&version3))) || static_cast<ID3D12Device*>(version3.Get()) != device) {
        BDX_WARN("Memory guard: this device is of an unknown make, not used");
        return;
    }
    g_s = new State;
    State& s = *g_s;
    s.device     = device;
    s.waitMs     = want.wait;
    s.waitLoadMs = want.waitLoad;
    s.early      = want.early;
    s.trace      = removed::Tracing();
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s.toMs = 1000.0 / static_cast<double>(f.QuadPart);
    if (s.waitMs || s.waitLoadMs) {
        s.reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        s.timer   = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!s.timer) s.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!s.reached || !s.timer) {
            BDX_ERROR("Memory guard: no event or timer (error %lu), it does not wait for mappings", GetLastError());
            s.waitMs = s.waitLoadMs = 0;
        }
    }
    if (s.early) {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&s.adapter))))
            BDX_WARN("Memory guard: the video memory's budget is not known, nothing is mapped early");
        s.roomy = g_roomy(s);
    }
    if (want.log) {
        if (_wfopen_s(&s.csv, (GameDirectory() + L"memory.csv").c_str(), L"w") != 0) s.csv = nullptr;
        if (s.csv) fprintf(s.csv, "frame,busy,made,made_ms,early,enqueued,objects,at_once,late,wait_ms,wait_max,evicted,behind,qpc\n");
        else BDX_WARN("Memory guard: memory.csv cannot be written");
    }
    void** const table = *reinterpret_cast<void***>(device);
    s.committed = reinterpret_cast<PFN_Committed>(table[kSlotCommitted]);
    s.resident  = reinterpret_cast<PFN_Resident>(table[kSlotMakeResident]);
    s.evict     = reinterpret_cast<PFN_Evict>(table[kSlotEvict]);
    s.enqueue   = reinterpret_cast<PFN_Enqueue>(table[kSlotEnqueueResident]);
    if (s.early == 3) {
        s.mapper = std::thread(&Mapper, std::ref(s));
        SetThreadPriority(s.mapper.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);  // someone who draws may be waiting for it
    }
    if (!Patch(&table[kSlotEnqueueResident], reinterpret_cast<void*>(&HookEnqueue)) || !Patch(&table[kSlotEvict], reinterpret_cast<void*>(&HookEvict)) ||
        !Patch(&table[kSlotCommitted], reinterpret_cast<void*>(&HookCommitted))) {
        s.off = true;
        BDX_ERROR("Memory guard: the device's table cannot be changed (error %lu), not used", GetLastError());
        return;
    }
    BDX_INFO("Memory guard: PageWait=%d PageWaitLoad=%d MapEarly=%d MemoryLog=%d, resources are %snamed", s.waitMs, s.waitLoadMs, s.early, s.csv != nullptr, s.trace ? "" : "not ");
}

}

Relay::Relay() { ++t_relay; }
Relay::~Relay() { --t_relay; }

void Install(ID3D12Device* device)
{
    if (g_s || !device) return;
    const Config& c = GetConfig();
    const bool on = c.GetInt("Renderer", "MemoryGuard", 0) != 0;
    Settings w;
    w.wait     = std::clamp(c.GetInt("Renderer", "PageWait", on ? 100 : 0), 0, 1000);
    w.waitLoad = std::clamp(c.GetInt("Renderer", "PageWaitLoad", w.wait), 0, 1000);
    w.early    = std::clamp(c.GetInt("Renderer", "MapEarly", on ? 3 : 0), 0, 3);
    w.log      = c.GetInt("Renderer", "MemoryLog", 0) != 0;
    if (!w.wait && !w.waitLoad && !w.early && !w.log) return;
    Start(device, w);
}

void Frame(uint64_t frame)
{
    if (!g_s) return;
    State& s = *g_s;
    const uint32_t count = ++s.frames;
    if (s.early && count % 60 == 0) s.roomy = g_roomy(s);
    Counts total;
    bool report = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        const Counts& n = s.now;
        uint32_t& slot = s.made[count % kWindow];
        s.inWindow += n.made - slot;
        slot = n.made;
        const bool busy = s.inWindow >= kBusy;
        report = (s.busy && !busy) || count % 1200 == 0;  // a load is over
        s.busy = busy;
        if (s.csv) {
            fprintf(s.csv, "%llu,%d,%u,%.3f,%u,%u,%u,%u,%u,%.3f,%.3f,%u,%u,%lld\n", frame, busy, n.made, n.madeMs, n.early, n.enqueued, n.objects, n.atOnce, n.late, n.waitMs, n.waitMax, n.evicted, n.behind, Now());
            if (count % 60 == 0) fflush(s.csv);
        }
        s.all.Add(s.now);
        s.now = {};
        total = s.all;
    }
    if (report) BDX_INFO("Memory guard, frame %llu: %s", frame, Summary(total).c_str());
}

void Shutdown()
{
    if (!g_s) return;
    State& s = *g_s;
    s.off = true;  // the hooks stay
    {
        std::lock_guard<std::mutex> lock(s.ahead);
        s.stop = true;
    }
    s.work.notify_all();
    if (s.mapper.joinable()) s.mapper.join();  // it lets go of what it still had, unmapped
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.csv) fclose(s.csv);
    s.csv = nullptr;
}

std::string Describe()
{
    if (!g_s) return "memory guard: off\n";
    State& s = *g_s;
    std::unique_lock<std::mutex> lock(s.mutex, std::defer_lock);
    for (int i = 0; i < 50 && !lock.try_lock(); ++i) Sleep(2);
    if (!lock.owns_lock()) return "memory guard: busy, no answer\n";
    if (s.csv) fflush(s.csv);  // the process may end here
    char line[256];
    Counts total = s.all;
    total.Add(s.now);
    snprintf(line, sizeof(line), "memory guard: PageWait=%d PageWaitLoad=%d MapEarly=%d, its frame %u, %s, %u made in %u frames\n  ", s.waitMs, s.waitLoadMs, s.early, s.frames.load(),
             s.busy ? "a load" : "no load", s.inWindow + s.now.made, kWindow);
    std::string text = line + Summary(total) + "\n";
    if (s.early == 3) {
        std::unique_lock<std::mutex> ahead(s.ahead, std::defer_lock);
        for (int i = 0; i < 50 && !ahead.try_lock(); ++i) Sleep(2);
        if (ahead.owns_lock())
            snprintf(line, sizeof(line), "  our thread mapped %llu of %llu in %u calls, %.1f ms, longest %.2f%s\n", s.mapped, s.queued, s.calls, s.callsMs, s.callsMax, s.refused ? "; GAVE UP after a failure" : "");
        else snprintf(line, sizeof(line), "  our thread: busy, no answer\n");
        text += line;
    }
    text += "  the last mappings, the newest first: ms before this report, frame, resources, fence value, ms waited, ms the call took, behind, ms since our thread's last mapping\n";
    const long long now = Now();
    for (auto p = s.pagings.rbegin(); p != s.pagings.rend(); ++p) {
        snprintf(line, sizeof(line), "    %.1f, %u, %u, %llu, %.2f, %.2f, %u, %.2f, %s\n", (now - p->at) * s.toMs, p->frame, p->n, p->value, p->ms, p->call, p->behind, p->age, p->ready ? "ready" : "NOT READY: left to the queue");
        text += line;
    }
    return text;
}

std::string Describe(const D3D12_DRED_PAGE_FAULT_OUTPUT& fault)
{
    if (!g_s || !g_s->trace) return "";
    State& s = *g_s;
    std::unique_lock<std::mutex> lock(s.mutex, std::defer_lock);
    for (int i = 0; i < 50 && !lock.try_lock(); ++i) Sleep(2);
    if (!lock.owns_lock()) return "  memory guard: busy, no answer\n";
    std::string text;
    const long long now = Now();
    for (const D3D12_DRED_ALLOCATION_NODE* list : {fault.pHeadExistingAllocationNode, fault.pHeadRecentFreedAllocationNode}) {
        const D3D12_DRED_ALLOCATION_NODE* node = list;
        for (int i = 0; node && i < 32; ++i, node = node->pNext) {
            const std::string name = node->ObjectNameA ? node->ObjectNameA : node->ObjectNameW ? Narrow(node->ObjectNameW) : "";
            unsigned serial = 0;
            if (sscanf_s(name.c_str(), "9on12 #%u", &serial) != 1 || serial >= s.bySerial.size()) continue;
            const History& h = *s.bySerial[serial];
            char line[400];
            snprintf(line, sizeof(line), "  memory guard: #%u made %.1f ms ago in its frame %u (now %u)%s; mapping asked for %u times", serial, (now - h.made) * s.toMs, h.frame, s.frames.load(),
                     h.early ? ", mapped early" : "", h.asked);
            text += line;
            if (h.mapped) {
                snprintf(line, sizeof(line), ", mapped by our thread %.2f ms after it was made, %.1f ms ago", (h.mapped - h.made) * s.toMs, (now - h.mapped) * s.toMs);
                text += line;
            }
            else if (s.early == 3) text += ", not mapped by our thread";
            if (h.asked) {
                snprintf(line, sizeof(line), ", last %.1f ms ago in frame %u, fence value %llu, ", (now - h.askedAt) * s.toMs, h.askedFrame, h.value);
                text += line;
                if (h.readyAt) snprintf(line, sizeof(line), "ready after %.2f ms", (h.readyAt - h.askedAt) * s.toMs);
                else snprintf(line, sizeof(line), "not ready when we went on");
                text += line;
            }
            if (h.evicted) snprintf(line, sizeof(line), "; evicted %u times, last %.1f ms ago\n", h.evicted, (now - h.evictedAt) * s.toMs);
            else snprintf(line, sizeof(line), "; never evicted\n");
            text += line;
        }
    }
    return text.empty() ? "  memory guard: not a resource that D3D9On12 made by CreateCommittedResource\n" : text;
}

}
