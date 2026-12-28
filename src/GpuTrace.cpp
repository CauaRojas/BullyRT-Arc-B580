#include "GpuTrace.h"
#include "Config.h"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace bdx12::gputrace {
namespace {

constexpr uint32_t kLists = 256, kFrames = 64, kShownFrames = 24, kShownLists = 24;
constexpr size_t   kBytes = 65536;
constexpr int      kCounts = static_cast<int>(Count::kNumber);
enum Mark { kReached, kBeforeDone, kDone, kMarks };

struct List { uint32_t number; const char* who; uint64_t frame, fence; long long begun, run; };
struct Row { uint64_t frame, signaled, completed; long long at; uint32_t counts[kCounts]; };

std::atomic<bool>     g_on{false};
ComPtr<ID3D12Heap>     g_heap;
ComPtr<ID3D12Resource> g_buffer;
D3D12_GPU_VIRTUAL_ADDRESS g_address = 0;
const volatile uint32_t*  g_marks = nullptr;  // never freed: the report may come at any time
std::atomic<uint32_t>  g_counts[kCounts];
std::mutex             g_mutex;  // the tables; held for a few copies only
List                   g_lists[kLists];
Row                    g_rows[kFrames];
uint32_t               g_number = 0, g_rowCount = 0;
uint64_t               g_frame = 0;
double                 g_toMs = 0;

long long Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

template <typename... T>
std::string Format(const char* format, T... values)
{
    char text[400];
    snprintf(text, sizeof(text), format, values...);
    return text;
}

// The way DRED keeps its own notes: a heap made of memory of this process.
HRESULT MakeMarks(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_EXISTING_HEAPS can = {};
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &can, sizeof(can));
    if (FAILED(hr)) return hr;
    if (!can.Supported) return DXGI_ERROR_UNSUPPORTED;
    ComPtr<ID3D12Device3> device3;
    hr = device->QueryInterface(IID_PPV_ARGS(&device3));
    if (FAILED(hr)) return hr;
    void* const memory = VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory) return E_OUTOFMEMORY;
    hr = device3->OpenExistingHeapFromAddress(memory, IID_PPV_ARGS(&g_heap));
    if (SUCCEEDED(hr)) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width            = kBytes;
        d.Height           = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels        = 1;
        d.SampleDesc.Count = 1;
        d.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags            = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;  // what such a heap asks for
        hr = device->CreatePlacedResource(g_heap.Get(), 0, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_buffer));
    }
    if (FAILED(hr)) {
        g_heap.Reset();
        VirtualFree(memory, 0, MEM_RELEASE);
        return hr;
    }
    g_buffer->SetName(L"BullyDX12 GPU marks");
    g_address = g_buffer->GetGPUVirtualAddress();
    g_marks   = static_cast<const volatile uint32_t*>(memory);
    return S_OK;
}

void Write(ID3D12GraphicsCommandList* list, UINT count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* what, const D3D12_WRITEBUFFERIMMEDIATE_MODE* how)
{
    ComPtr<ID3D12GraphicsCommandList2> list2;
    if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list2)))) list2->WriteBufferImmediate(count, what, how);
}

std::string Line(const char* title, uint32_t number)
{
    const List& l = g_lists[number % kLists];
    if (!number) return Format("  %s: none yet\n", title);
    if (l.number != number) return Format("  %s: list %u\n", title, number);
    return Format("  %s: list %u, %s, frame %llu\n", title, number, l.who, static_cast<unsigned long long>(l.frame));
}

}

bool On() { return g_on.load(std::memory_order_relaxed); }

void Install(ID3D12Device* device)
{
    if (On() || !device || GetConfig().GetInt("Renderer", "GpuTrace", 1) == 0) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_toMs = 1000.0 / static_cast<double>(f.QuadPart);
    const HRESULT hr = MakeMarks(device);
    if (FAILED(hr)) BDX_WARN("GPU trace: no marks by the GPU (%s), frames and lists only", HResultName(hr));
    else BDX_INFO("GPU trace: on, written to removed.txt if the device is lost");
    g_on = true;
}

void Shutdown()
{
    g_on      = false;
    g_address = 0;
    g_buffer.Reset();
    g_heap.Reset();
}

void Add(Count what, uint32_t n) { g_counts[static_cast<int>(what)].fetch_add(n, std::memory_order_relaxed); }

uint32_t Begin(ID3D12GraphicsCommandList* list, const char* who)
{
    if (!On()) return 0;
    uint32_t number;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        number = ++g_number;
        g_lists[number % kLists] = {number, who, g_frame, 0, Now(), 0};
    }
    Add(Count::Lists);
    if (g_address) {
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER what[] = {{g_address + 4 * kReached, number}, {g_address + 4 * kBeforeDone, number}};
        const D3D12_WRITEBUFFERIMMEDIATE_MODE      how[]  = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
        Write(list, 2, what, how);
    }
    return number;
}

void End(ID3D12GraphicsCommandList* list, uint32_t number)
{
    if (!number || !g_address) return;
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER what = {g_address + 4 * kDone, number};
    const D3D12_WRITEBUFFERIMMEDIATE_MODE      how  = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    Write(list, 1, &what, &how);
}

void Run(uint32_t number, uint64_t fenceValue)
{
    if (!number) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    List& l = g_lists[number % kLists];
    if (l.number != number) return;
    l.fence = fenceValue;
    l.run   = Now();
}

void Frame(uint64_t frame, uint64_t signaled, uint64_t completed)
{
    if (!On()) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    Row& r = g_rows[g_rowCount++ % kFrames];
    r = {frame, signaled, completed, Now(), {}};
    for (int i = 0; i < kCounts; ++i) r.counts[i] = g_counts[i].exchange(0, std::memory_order_relaxed);
    g_frame = frame + 1;  // of the lists from here on
}

std::string Describe()
{
    if (!On()) return "GPU trace: off ([Renderer] GpuTrace=1)\n";
    const uint32_t reached = g_marks ? g_marks[kReached] : 0, before = g_marks ? g_marks[kBeforeDone] : 0, done = g_marks ? g_marks[kDone] : 0;
    const long long now = Now();
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string text = "GPU trace, our own lists in the order of the queue:\n";
    if (!g_marks) text += "  the GPU left no marks\n";
    else {
        uint32_t sent = 0;
        for (const List& l : g_lists) if (l.run) sent = std::max(sent, l.number);
        text += Line("last sent", sent) + Line("last the GPU came to", reached) + Line("last with everything before it done", before) + Line("last done", done);
        if (done >= sent) text += "  stopped: after all of our lists, in the game's own drawing or in nothing of this process\n";
        else if (before > done) text += Line("stopped inside", before);
        else text += Line("stopped after", done) + Line("  and before, in the game's own drawing between the two or waiting", done + 1);
    }
    text += "  list, who, frame, recorded ms ago, sent ms ago, fence\n";
    for (uint32_t n = g_number > kShownLists ? g_number - kShownLists + 1 : 1; n && n <= g_number; ++n) {
        const List& l = g_lists[n % kLists];
        text += Format("  %u, %s, %llu, %.1f, %.1f, %llu\n", l.number, l.who, static_cast<unsigned long long>(l.frame), (now - l.begun) * g_toMs,
                       l.run ? (now - l.run) * g_toMs : -1.0, static_cast<unsigned long long>(l.fence));
    }
    text += "  frame, ended ms ago, fence sent, fence done, made, loaded ahead, let go of, unwrapped, lists\n";
    for (uint32_t i = g_rowCount > kShownFrames ? g_rowCount - kShownFrames : 0; i < g_rowCount; ++i) {
        const Row& r = g_rows[i % kFrames];
        text += Format("  %llu, %.1f, %llu, %llu, %u, %u, %u, %u, %u\n", static_cast<unsigned long long>(r.frame), (now - r.at) * g_toMs,
                       static_cast<unsigned long long>(r.signaled), static_cast<unsigned long long>(r.completed), r.counts[0], r.counts[1], r.counts[2], r.counts[3], r.counts[4]);
    }
    text += "  since then:";
    for (const auto& c : g_counts) text += Format(" %u", c.load(std::memory_order_relaxed));
    return text + "\n";
}

}
