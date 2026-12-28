// Memory for new meshes and textures, cut from large blocks made beforehand.
//
// Every new mesh used to make four committed resources (upload, structure, scratch, attributes) and every texture two; the
// first of the four and the scratch died three frames later. Each is a call into the kernel, one after the other, while the
// game waits for the slot. Here a mesh costs four look-ups in a map. What is built, and in which frame, is the same.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "RangeAllocator.h"

struct IngestSlice {
    ID3D12Resource*           resource = nullptr;  // owned by its pool
    uint8_t*                  mapped = nullptr;    // upload pools
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
    UINT64                    offset = 0, size = 0;
    uint32_t                  block = 0;
    explicit operator bool() const { return resource != nullptr; }
};

inline D3D12_HEAP_FLAGS NotZeroed(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o = {};  // the runtime that knows this structure also knows the flag
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o, sizeof(o))) ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : D3D12_HEAP_FLAG_NONE;
}

// One kind of buffer. Only the bridge's own thread calls Alloc and Free; Prepare runs on the helper's.
class BufferPool {
public:
    bool Init(ID3D12Device* device, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, UINT64 blockBytes)
    {
        m_device = device; m_heap = heap; m_flags = flags; m_state = state; m_blockBytes = blockBytes;
        std::unique_ptr<Block> first = Make(blockBytes);
        if (!first) return false;
        m_blocks.push_back(std::move(first));
        return true;
    }

    IngestSlice Alloc(UINT64 bytes)
    {
        const UINT64 size = (std::max<UINT64>(bytes, 1) + kAlign - 1) & ~(kAlign - 1);
        for (uint32_t i = 0; i < m_blocks.size(); ++i)
            if (IngestSlice s = Cut(i, size)) return s;
        std::unique_ptr<Block> more;
        if (size <= m_blockBytes) {
            std::lock_guard<std::mutex> lock(m_spareMutex);
            more = std::move(m_spare);
        }
        if (!more) {  // the helper was not quick enough, or the thing is larger than a block
            more = Make(std::max(size, m_blockBytes));
            ++m_late;
        }
        if (!more) return {};
        m_blocks.push_back(std::move(more));
        m_wantSpare = false;
        return Cut(static_cast<uint32_t>(m_blocks.size() - 1), size);
    }

    // The GPU must be done with it.
    void Free(const IngestSlice& s) { if (s) m_blocks[s.block]->ranges.Free(s.offset, s.size); }

    // True once when the last block is running low.
    bool WantsSpare()
    {
        if (m_wantSpare || FreeBytes() > m_blockBytes / 4) return false;
        return m_wantSpare = true;
    }
    void Prepare()
    {
        {
            std::lock_guard<std::mutex> lock(m_spareMutex);
            if (m_spare) return;
        }
        std::unique_ptr<Block> made = Make(m_blockBytes);
        std::lock_guard<std::mutex> lock(m_spareMutex);
        m_spare = std::move(made);
    }

    UINT64   FreeBytes() const { UINT64 n = 0; for (const auto& b : m_blocks) n += b->ranges.FreeBytes(); return n; }
    UINT64   Bytes() const { UINT64 n = 0; for (const auto& b : m_blocks) n += b->ranges.Size(); return n; }
    size_t   Blocks() const { return m_blocks.size(); }
    uint32_t Late() const { return m_late; }

private:
    static constexpr UINT64 kAlign = 512;  // structures and scratch need 256, texture rows in an upload buffer 512

    struct Block {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        uint8_t*       mapped = nullptr;
        RangeAllocator ranges;
    };

    std::unique_ptr<Block> Make(UINT64 bytes) const
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = m_heap;
        D3D12_RESOURCE_DESC d = {};
        d.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width            = bytes;
        d.Height           = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels        = 1;
        d.SampleDesc.Count = 1;
        d.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags            = m_flags;
        auto b = std::make_unique<Block>();
        if (FAILED(m_device->CreateCommittedResource(&hp, NotZeroed(m_device), &d, m_state, nullptr, IID_PPV_ARGS(&b->resource)))) return nullptr;
        const D3D12_RANGE none = {0, 0};
        if (m_heap == D3D12_HEAP_TYPE_UPLOAD && FAILED(b->resource->Map(0, &none, reinterpret_cast<void**>(&b->mapped)))) return nullptr;
        b->ranges = RangeAllocator(bytes);
        return b;
    }

    IngestSlice Cut(uint32_t index, UINT64 size)
    {
        Block& b = *m_blocks[index];
        if (b.ranges.FreeBytes() < size) return {};
        const UINT64 at = b.ranges.Alloc(size);
        if (at == RangeAllocator::kNone) return {};
        return {b.resource.Get(), b.mapped ? b.mapped + at : nullptr, b.resource->GetGPUVirtualAddress() + at, at, size, index};
    }

    ID3D12Device*         m_device = nullptr;
    D3D12_HEAP_TYPE       m_heap = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_FLAGS  m_flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_RESOURCE_STATES m_state = D3D12_RESOURCE_STATE_COMMON;
    UINT64                m_blockBytes = 0;
    std::vector<std::unique_ptr<Block>> m_blocks;
    bool                  m_wantSpare = false;
    uint32_t              m_late = 0;
    std::mutex            m_spareMutex;
    std::unique_ptr<Block> m_spare;
};

// Textures live as long as the bridge: they are laid one behind the other. Same threads as above.
class TexturePool {
public:
    bool Init(ID3D12Device* device, UINT64 blockBytes)
    {
        m_device = device; m_blockBytes = blockBytes;
        m_heap = Make(blockBytes);
        return m_heap != nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> Create(const D3D12_RESOURCE_DESC& desc)
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> made;
        const D3D12_RESOURCE_ALLOCATION_INFO need = m_device->GetResourceAllocationInfo(0, 1, &desc);
        if (need.SizeInBytes == UINT64_MAX || need.SizeInBytes > m_blockBytes || need.Alignment > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return made;
        UINT64 at = (m_used + need.Alignment - 1) & ~(need.Alignment - 1);
        if (at + need.SizeInBytes > m_blockBytes) {
            Microsoft::WRL::ComPtr<ID3D12Heap> more;
            {
                std::lock_guard<std::mutex> lock(m_spareMutex);
                more = std::move(m_spare);
            }
            if (!more) { more = Make(m_blockBytes); ++m_late; }
            if (!more) return made;
            m_heap = more;  // the textures in the old one keep it alive
            m_wantSpare = false;
            ++m_blocks;
            at = 0;
        }
        if (FAILED(m_device->CreatePlacedResource(m_heap.Get(), at, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&made)))) return nullptr;
        m_used = at + need.SizeInBytes;
        return made;
    }

    bool WantsSpare()
    {
        if (m_wantSpare || m_blockBytes - m_used > m_blockBytes / 4) return false;
        return m_wantSpare = true;
    }
    void Prepare()
    {
        {
            std::lock_guard<std::mutex> lock(m_spareMutex);
            if (m_spare) return;
        }
        Microsoft::WRL::ComPtr<ID3D12Heap> made = Make(m_blockBytes);
        std::lock_guard<std::mutex> lock(m_spareMutex);
        m_spare = std::move(made);
    }

    UINT64   Bytes() const { return m_blockBytes * m_blocks; }
    uint32_t Late() const { return m_late; }

private:
    Microsoft::WRL::ComPtr<ID3D12Heap> Make(UINT64 bytes) const
    {
        D3D12_HEAP_DESC d = {};
        d.SizeInBytes     = bytes;
        d.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        d.Alignment       = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        d.Flags           = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | NotZeroed(m_device);
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        if (FAILED(m_device->CreateHeap(&d, IID_PPV_ARGS(&heap)))) return nullptr;
        return heap;
    }

    ID3D12Device* m_device = nullptr;
    UINT64        m_blockBytes = 0, m_used = 0, m_blocks = 1;
    Microsoft::WRL::ComPtr<ID3D12Heap> m_heap, m_spare;
    std::mutex    m_spareMutex;
    bool          m_wantSpare = false;
    uint32_t      m_late = 0;
};

struct IngestPools {
    BufferPool  upload, structures, scratch, attributes;
    TexturePool textures;

    bool Init(ID3D12Device* device)
    {
        constexpr UINT64 MB = 1ull << 20;
        // A slot holds at most 16 MB, and three are under way at most.
        return upload.Init(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, 48 * MB) &&
               structures.Init(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, 96 * MB) &&
               scratch.Init(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 48 * MB) &&
               attributes.Init(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, 64 * MB) &&
               textures.Init(device, 96 * MB);
    }

    // Makes the next block before it is needed, on a thread of its own.
    void Start()
    {
        m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_thread = m_wake ? CreateThread(nullptr, 0, &Main, this, 0, nullptr) : nullptr;
        if (m_thread) SetThreadPriority(m_thread, THREAD_PRIORITY_BELOW_NORMAL);
    }
    void Maintain()
    {
        if (!m_thread) return;
        uint32_t want = 0;
        BufferPool* const all[] = {&upload, &structures, &scratch, &attributes};
        for (uint32_t i = 0; i < 4; ++i) if (all[i]->WantsSpare()) want |= 1u << i;
        if (textures.WantsSpare()) want |= 16;
        if (!want) return;
        m_want.fetch_or(want);
        SetEvent(m_wake);
    }
    void Stop()
    {
        if (!m_thread) return;
        m_stop = true;
        SetEvent(m_wake);
        WaitForSingleObject(m_thread, INFINITE);
        CloseHandle(m_thread);
        CloseHandle(m_wake);
        m_thread = nullptr;
    }
    ~IngestPools() { Stop(); }

private:
    static DWORD WINAPI Main(void* p)
    {
        IngestPools& me = *static_cast<IngestPools*>(p);
        for (;;) {
            WaitForSingleObject(me.m_wake, INFINITE);
            if (me.m_stop) return 0;
            const uint32_t want = me.m_want.exchange(0);
            BufferPool* const all[] = {&me.upload, &me.structures, &me.scratch, &me.attributes};
            for (uint32_t i = 0; i < 4; ++i) if (want & (1u << i)) all[i]->Prepare();
            if (want & 16) me.textures.Prepare();
        }
    }
    HANDLE                m_wake = nullptr, m_thread = nullptr;
    std::atomic<uint32_t> m_want{0};
    std::atomic<bool>     m_stop{false};
};
