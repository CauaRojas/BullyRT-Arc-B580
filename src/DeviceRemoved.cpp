#include "DeviceRemoved.h"
#include "Config.h"
#include "ExtensionManager.h"
#include "GpuTrace.h"
#include "HeapPool.h"
#include "MemoryGuard.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>

namespace bdx12::removed {
namespace {

struct State {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence>  fence;  // never signalled by us: only the loss of the device completes it
    HANDLE               gone = nullptr, stop = nullptr, thread = nullptr;
};
State             g_state;
std::atomic<bool> g_lost{false};
std::atomic<int>  g_action{2};
std::atomic<int>  g_dred{0};
std::mutex        g_first;  // whoever sees it first reports

void EndProcess(HRESULT reason) { TerminateProcess(GetCurrentProcess(), static_cast<UINT>(reason)); }
void (*g_end)(HRESULT) = &EndProcess;

constexpr const char* kOps[] = {
    "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect", "Dispatch", "CopyBufferRegion",
    "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView",
    "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission"};

std::string Format(const char* format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    return text;
}

std::string Name(const char* a, const wchar_t* w)
{
    return a ? a : w ? Narrow(w) : "unnamed";
}

std::string OpName(D3D12_AUTO_BREADCRUMB_OP op)
{
    const auto i = static_cast<size_t>(op);
    if (i < std::size(kOps)) return kOps[i];
    if (op == D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE) return "BuildRaytracingAccelerationStructure";
    if (op == D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS) return "DispatchRays";
    return Format("operation %u", static_cast<UINT>(op));
}

std::string Allocations(const char* title, const D3D12_DRED_ALLOCATION_NODE* node)
{
    std::string text = Format("  %s:%s\n", title, node ? "" : " none");
    for (int i = 0; node && i < 32; ++i, node = node->pNext)
        text += Format("    type %u, %s\n", static_cast<UINT>(node->AllocationType), Name(node->ObjectNameA, node->ObjectNameW).c_str());
    return text;
}

std::string Memory(ID3D12Device* device)
{
    std::string text;
    MEMORYSTATUSEX m = {sizeof(m)};
    if (GlobalMemoryStatusEx(&m)) text += Format("address space left %llu MB, commit left %llu MB\n", m.ullAvailVirtual >> 20, m.ullAvailPageFile >> 20);
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO v = {};
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &v)))
        text += Format("video memory of this process %llu MB of %llu MB\n", v.CurrentUsage >> 20, v.Budget >> 20);
    else text += "video memory: not available\n";
    return text;
}
std::string (*g_memory)(ID3D12Device*) = &Memory;

std::string Dred(ID3D12Device* device)
{
    if (!g_dred) return "DRED was off ([Renderer] Dred=1 or 2)\n";
    ComPtr<ID3D12DeviceRemovedExtendedData> data;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&data));
    if (FAILED(hr)) return Format("DRED: not available: %s\n", HResultName(hr));
    std::string text;
    D3D12_DRED_PAGE_FAULT_OUTPUT fault = {};
    hr = data->GetPageFaultAllocationOutput(&fault);
    if (SUCCEEDED(hr)) text += Describe(fault) + "  " + heappool::Describe(fault.PageFaultVA) + "\n" + memoryguard::Describe(fault);
    else text += Format("DRED page fault: %s\n", HResultName(hr));
    if (g_dred >= 2) {
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs = {};
        hr = data->GetAutoBreadcrumbsOutput(&crumbs);
        text += SUCCEEDED(hr) ? Describe(crumbs) : Format("DRED breadcrumbs: %s\n", HResultName(hr));
    }
    return text;
}

void Write(const std::string& text)
{
    FILE* file = nullptr;
    if (_wfopen_s(&file, (GameDirectory() + L"removed.txt").c_str(), L"a") != 0 || !file) {
        BDX_ERROR("Device removed: removed.txt cannot be written");
        return;
    }
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
}

// Each part goes to the disk before the next is asked for: a driver that has just failed may not answer the next question.
void Report(ID3D12Device* device, const char* where, HRESULT seen, HRESULT reason)
{
    const auto part = [](const std::string& text) {
        Write(text);
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find('\n', at), text.size());
            if (end > at) BDX_ERROR("Device removed: %s", text.substr(at, end - at).c_str());
            at = end + 1;
        }
    };
    SYSTEMTIME t;
    GetLocalTime(&t);
    const Config& c = GetConfig();
    part(Format("%04u-%02u-%02u %02u:%02u:%02u.%03u process %lu, frame %llu: the D3D12 device was removed, reason %s (0x%08lX), seen at %s (%s)\n",
                t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(),
                static_cast<unsigned long long>(ExtensionManager::Get().GetFrameIndex()), HResultName(reason), static_cast<unsigned long>(reason), where, HResultName(seen)));
    part(Format("switches: HeapPool=%d HeapPoolKinds=%d HeapPoolReuse=%d HeapPoolAhead=%d AvoidLock=%d OneDirect3D=%d InlineWorld=%d Splice=%d PreloadMs=%d Dred=%d OnDeviceRemoved=%d SkipSameIndices=%d OwnPresent=%d LateFlush=%d\n",
                c.GetInt("Renderer", "HeapPool", 0), c.GetInt("Renderer", "HeapPoolKinds", 3), c.GetInt("Renderer", "HeapPoolReuse", 1), c.GetInt("Renderer", "HeapPoolAhead", 0), c.GetInt("Renderer", "AvoidLock", 0),
                c.GetInt("Renderer", "OneDirect3D", 0), c.GetInt("Renderer", "InlineWorld", 0), c.GetInt("Renderer", "Splice", 0), c.GetInt("Renderer", "PreloadMs", 0), g_dred.load(), g_action.load(),
                c.GetInt("Renderer", "SkipSameIndices", 0), c.GetInt("Renderer", "OwnPresent", 0), c.GetInt("Renderer", "LateFlush", 0)));
    part(heappool::Describe(0) + "\n");
    part(memoryguard::Describe());
    part(gputrace::Describe());
    part(Dred(device));
    part(g_memory(device));
}

struct Case { ComPtr<ID3D12Device> device; const char* where; HRESULT seen, reason; };
DWORD WINAPI Reporter(void* self)
{
    const std::unique_ptr<Case> c(static_cast<Case*>(self));
    Report(c->device.Get(), c->where, c->seen, c->reason);
    return 0;
}
constexpr DWORD kPatience = 10000;  // the questions go to a driver that has just failed

bool Check(const char* where, HRESULT seen)
{
    if (g_lost) return true;
    // Before the lock: a second thread must not go on drawing while the first writes.
    const HRESULT reason = g_state.device ? g_state.device->GetDeviceRemovedReason() : S_OK;
    if (reason == S_OK) return false;
    g_lost = true;
    static bool reported = false;
    {
        std::lock_guard<std::mutex> lock(g_first);
        if (reported) return true;
        reported = true;
        auto c = std::make_unique<Case>(Case{g_state.device, where, seen, reason});
        const HANDLE thread = CreateThread(nullptr, 0, &Reporter, c.get(), 0, nullptr);
        if (!thread) Reporter(c.release());
        else {
            c.release();
            if (WaitForSingleObject(thread, kPatience) != WAIT_OBJECT_0) BDX_ERROR("Device removed: the report did not finish in %lu ms", kPatience);
            CloseHandle(thread);
        }
    }
    if (g_action == 2) {
        BDX_ERROR("Device removed: the game cannot go on, its process ends with exit code 0x%08lX", static_cast<unsigned long>(reason));
        g_end(reason);
    } else if (g_action == 1) {
        BDX_ERROR("Device removed: the game cannot go on, nothing is drawn any more");
    }
    return true;
}

DWORD WINAPI Watcher(void*)
{
    const HANDLE events[] = {g_state.stop, g_state.gone};
    if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return 0;
    if (!Check("the watching fence", DXGI_ERROR_DEVICE_REMOVED)) BDX_ERROR("Device removed: the watching fence completed, but the device gives no reason");
    return 0;
}

}

void Prepare()
{
    g_action = std::clamp(GetConfig().GetInt("Renderer", "OnDeviceRemoved", 2), 0, 2);
    const int level = std::clamp(GetConfig().GetInt("Renderer", "Dred", 0), 0, 2);
    if (!level) return;
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
    const HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&settings));
    if (FAILED(hr)) {
        BDX_WARN("DRED is not available: %s", HResultName(hr));
        return;
    }
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetAutoBreadcrumbsEnablement(level >= 2 ? D3D12_DRED_ENABLEMENT_FORCED_ON : D3D12_DRED_ENABLEMENT_FORCED_OFF);
    g_dred = level;
    BDX_INFO("DRED: page faults%s are recorded", level >= 2 ? " and breadcrumbs" : "");
}

void Watch(ID3D12Device* device)
{
    if (g_state.device || !device) return;
    g_state.device = device;
    HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_state.fence));
    g_state.gone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_state.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (SUCCEEDED(hr) && g_state.gone && g_state.stop) {
        hr = g_state.fence->SetEventOnCompletion(UINT64_MAX, g_state.gone);
        if (SUCCEEDED(hr)) g_state.thread = CreateThread(nullptr, 0, &Watcher, nullptr, 0, nullptr);
    }
    if (!g_state.thread) BDX_WARN("Device removed: no watching thread (%s, error %lu), only failed calls will tell", HResultName(hr), GetLastError());
}

void Stop()
{
    if (g_state.thread) {
        SetEvent(g_state.stop);
        WaitForSingleObject(g_state.thread, 5000);
        CloseHandle(g_state.thread);
        g_state.thread = nullptr;
    }
    g_state.fence.Reset();
    g_state.device.Reset();
}

bool Lost() { return g_lost.load(std::memory_order_acquire); }
bool Holding() { return Lost() && g_action != 0; }
bool Tracing() { return g_dred != 0; }

void Failed(const char* where, HRESULT hr)
{
    if (FAILED(hr)) Check(where, hr);
}

std::string Describe(const D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT& output)
{
    std::string text = "DRED breadcrumbs, lists that were begun and not finished:\n";
    int lists = 0, finished = 0, waiting = 0;
    const D3D12_AUTO_BREADCRUMB_NODE* n = output.pHeadAutoBreadcrumbNode;
    for (int i = 0; n && i < 4096; ++i, n = n->pNext) {
        const UINT32 count = n->BreadcrumbCount, done = n->pLastBreadcrumbValue ? std::min(*n->pLastBreadcrumbValue, count) : 0;
        if (done == count) { ++finished; continue; }
        if (done == 0) { ++waiting; continue; }
        if (++lists > 8) continue;
        text += Format("  list %s on %s: %u of %u done\n", Name(n->pCommandListDebugNameA, n->pCommandListDebugNameW).c_str(),
                       Name(n->pCommandQueueDebugNameA, n->pCommandQueueDebugNameW).c_str(), done, count);
        if (!n->pCommandHistory) continue;
        for (UINT32 k = done > 8 ? done - 8 : 0; k < std::min(count, done + 4); ++k)
            text += Format("    %s %u %s\n", k < done ? "done   " : k == done ? "stopped" : "not yet", k, OpName(n->pCommandHistory[k]).c_str());
    }
    return text + Format("  %d begun, %d finished, %d not begun\n", lists, finished, waiting);
}

std::string Describe(const D3D12_DRED_PAGE_FAULT_OUTPUT& output)
{
    if (!output.PageFaultVA && !output.pHeadExistingAllocationNode && !output.pHeadRecentFreedAllocationNode) return "DRED page fault: none recorded\n";
    return Format("DRED page fault at 0x%llX\n", output.PageFaultVA) + Allocations("allocations there", output.pHeadExistingAllocationNode) +
           Allocations("allocations freed there", output.pHeadRecentFreedAllocationNode);
}

}
