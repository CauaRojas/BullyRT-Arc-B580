#include "PipelineCache.h"
#include "Config.h"
#include "Pace.h"

#include <atomic>
#include <cstring>
#include <deque>
#include <new>
#include <unordered_map>

namespace bdx12::pipelines {
namespace {

using PFN_CreatePipeline = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PFN_CreateRoot     = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
enum : int { kSlotPipeline = 10, kSlotRoot = 16 };

constexpr uint32_t kMagic = 0x43505842, kVersion = 1;  // "BXPC"
constexpr size_t   kMaxFile = 32u << 20, kMaxPipelines = 3000, kMaxBlobs = 8000, kMaxBlob = 1u << 20;
constexpr UINT     kThreads = 2, kKeeper = kThreads;  // the keeper only writes the file and reads the predictions

// Predictions (predicted.bin): pipelines the game has not asked for yet, but would after the next door. Made offline from the
// game's shader files. Held while the 32-bit address space has room; then compiled only for the driver's cache; then not at all.
constexpr size_t    kMaxPredictedFile = 48u << 20, kMaxPredicted = 12000, kMaxKnownBlobs = 24000;
constexpr ULONGLONG kRoomToHold = 900ull << 20, kRoomToCompile = 600ull << 20;
constexpr uint32_t  kStateMagic = 0x53505842;  // "BXPS"
constexpr uint8_t   kMaxAttempts = 2;           // compiling it ended the process that often: not tried again
struct StateHeader { uint32_t magic, count; uint64_t seed; };

struct FileHeader { uint32_t magic, version; };
struct Chunk { uint32_t type, size; uint64_t hash; };
// kStarted without a kFinished after it: the last warm-up ended with the process. Then the file is not trusted again.
enum : uint32_t { kBlob = 1, kPipeline = 2, kStarted = 3, kFinished = 4 };

struct Blob {
    std::string                 bytes;
    ComPtr<ID3D12RootSignature> root;  // when it is one, and it exists
    uint32_t                    inFile = 0;  // its number in the file; 0: not in there
};
enum class Stage : uint8_t { Waiting, Working, Ready, Failed, InDriver };  // InDriver: compiled and let go, the driver's cache has it
struct Entry {
    Stage                       stage = Stage::Waiting;
    bool                        saved = false;  // in the file
    uint32_t                    predicted = 0;  // 1 + its place in the predictions
    ComPtr<ID3D12PipelineState> pipeline;
};
using Entries = std::unordered_map<std::string, Entry>;  // by description; elements never move

struct State {
    ID3D12Device*      device         = nullptr;
    std::atomic<ID3D12Device*> alias{nullptr};  // the same device, as D3D9On12 may hold it
    PFN_CreatePipeline createPipeline = nullptr;
    PFN_CreateRoot     createRoot     = nullptr;

    std::mutex                                         mutex;  // everything down to `unsaved`
    std::deque<Blob>                                   blobs;  // number n is blobs[n - 1]; 0 is none
    std::unordered_multimap<uint64_t, uint32_t>        blobsByHash;
    std::unordered_map<ID3D12RootSignature*, uint32_t> roots;  // all of them held by their blob: no address is used twice
    Entries                                            entries;
    std::vector<Entries::value_type*>                  waiting;
    size_t                                             nextWaiting = 0;
    std::string                                        unsaved;
    uint32_t                                           fileBlobs = 0, filePipelines = 0;
    std::vector<Entries::value_type*>                  predictions;
    size_t                                             nextPrediction = 0;

    HANDLE                stateFile = INVALID_HANDLE_VALUE, stateMap = nullptr;
    StateHeader*          state     = nullptr;  // followed by one byte per prediction: attempts that did not return
    HANDLE                knownDone = nullptr, predictionsLoaded = nullptr;
    std::atomic<uint32_t> predicting{0}, held{0}, released{0}, refused{0}, suspects{0}, predictedUsed{0}, fromDriver{0};
    std::atomic<bool>     noRoom{false};
    long long             predictionStart = 0;

    size_t                fileSize = 0;
    HANDLE                file     = INVALID_HANDLE_VALUE;
    HANDLE                stop     = nullptr;
    HANDLE                threads[kThreads + 1] = {};
    std::atomic<uint32_t> busy{0}, warmed{0}, broken{0};
    std::atomic<uint32_t> hits{0}, misses{0}, others{0}, early{0};
    std::atomic<long long> missTicks{0};
    long long             started = 0;
    std::atomic<bool>     off{false};
};
State* g_s = nullptr;  // never deleted: at the end of the process Direct3D may be gone before our destructors run

long long Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Ms(long long ticks)
{
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / static_cast<double>(f.QuadPart); }();
    return static_cast<double>(ticks) * scale;
}

// ---------------------------------------------------------------------------------------------------- description <-> bytes
// Field by field: the structures have padding, and that is not always zero.
struct Writer {
    std::string& out;
    template <typename T>
    void operator()(const T& v)
    {
        static_assert(sizeof(T) == 4 || sizeof(T) == 1, "plain fields only");
        out.append(reinterpret_cast<const char*>(&v), sizeof(T));
    }
};
struct Reader {
    const char *at, *end;
    bool        ok = true;
    template <typename T>
    void operator()(T& v)
    {
        static_assert(sizeof(T) == 4 || sizeof(T) == 1, "plain fields only");
        if (static_cast<size_t>(end - at) < sizeof(T)) { ok = false; v = {}; return; }
        memcpy(&v, at, sizeof(T));
        at += sizeof(T);
    }
};

// The same list for both directions. Everything but the shaders, the root signature and the input layout.
template <typename Io, typename Desc>
void Fields(Io& io, Desc& d)
{
    io(d.BlendState.AlphaToCoverageEnable);
    io(d.BlendState.IndependentBlendEnable);
    for (auto& t : d.BlendState.RenderTarget) {
        io(t.BlendEnable); io(t.LogicOpEnable); io(t.SrcBlend); io(t.DestBlend); io(t.BlendOp);
        io(t.SrcBlendAlpha); io(t.DestBlendAlpha); io(t.BlendOpAlpha); io(t.LogicOp); io(t.RenderTargetWriteMask);
    }
    io(d.SampleMask);
    auto& r = d.RasterizerState;
    io(r.FillMode); io(r.CullMode); io(r.FrontCounterClockwise); io(r.DepthBias); io(r.DepthBiasClamp); io(r.SlopeScaledDepthBias);
    io(r.DepthClipEnable); io(r.MultisampleEnable); io(r.AntialiasedLineEnable); io(r.ForcedSampleCount); io(r.ConservativeRaster);
    auto& z = d.DepthStencilState;
    io(z.DepthEnable); io(z.DepthWriteMask); io(z.DepthFunc); io(z.StencilEnable); io(z.StencilReadMask); io(z.StencilWriteMask);
    io(z.FrontFace.StencilFailOp); io(z.FrontFace.StencilDepthFailOp); io(z.FrontFace.StencilPassOp); io(z.FrontFace.StencilFunc);
    io(z.BackFace.StencilFailOp); io(z.BackFace.StencilDepthFailOp); io(z.BackFace.StencilPassOp); io(z.BackFace.StencilFunc);
    io(d.IBStripCutValue); io(d.PrimitiveTopologyType); io(d.NumRenderTargets);
    for (auto& f : d.RTVFormats) io(f);
    io(d.DSVFormat); io(d.SampleDesc.Count); io(d.SampleDesc.Quality); io(d.NodeMask); io(d.Flags);
}

struct Names { uint32_t root, vs, ps, gs; };

// Under the lock. 0: full or too large.
uint32_t Intern(State& s, const void* data, size_t size)
{
    if (!data || !size || size > kMaxBlob) return 0;
    const uint64_t hash = Fnv1a64(data, size);
    const auto range = s.blobsByHash.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        const std::string& b = s.blobs[it->second - 1].bytes;
        if (b.size() == size && !memcmp(b.data(), data, size)) return it->second;
    }
    if (s.blobs.size() >= kMaxKnownBlobs) return 0;
    s.blobs.emplace_back();
    s.blobs.back().bytes.assign(static_cast<const char*>(data), size);
    const uint32_t number = static_cast<uint32_t>(s.blobs.size());
    s.blobsByHash.emplace(hash, number);
    return number;
}

void AppendChunk(std::string& out, uint32_t type, const std::string& bytes)
{
    const Chunk c = {type, static_cast<uint32_t>(bytes.size()), Fnv1a64(bytes.data(), bytes.size())};
    out.append(reinterpret_cast<const char*>(&c), sizeof(c));
    out += bytes;
}

// Under the lock. The file numbers its blobs by their order there, and holds only those of pipelines that were really used.
void QueuePipeline(State& s, Entries::value_type& item)
{
    if (item.second.saved || s.filePipelines >= kMaxPipelines || s.fileBlobs + 4 > kMaxBlobs) return;
    std::string bytes = item.first;
    uint32_t names[4];
    memcpy(names, bytes.data(), sizeof(names));
    for (uint32_t& n : names) {
        if (!n) continue;
        Blob& blob = s.blobs[n - 1];
        if (!blob.inFile) {
            AppendChunk(s.unsaved, kBlob, blob.bytes);
            blob.inFile = ++s.fileBlobs;
        }
        n = blob.inFile;
    }
    bytes.replace(0, sizeof(names), reinterpret_cast<const char*>(names), sizeof(names));
    AppendChunk(s.unsaved, kPipeline, bytes);
    item.second.saved = true;
    ++s.filePipelines;
}

// Under the lock. False: not a pipeline this can describe.
bool Describe(State& s, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, std::string* out)
{
    if (!d.pRootSignature || d.HS.BytecodeLength || d.DS.BytecodeLength || d.StreamOutput.NumEntries || d.StreamOutput.NumStrides ||
        d.InputLayout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT || !d.VS.BytecodeLength) return false;
    const auto root = s.roots.find(d.pRootSignature);
    if (root == s.roots.end()) return false;
    const Names n = {root->second, Intern(s, d.VS.pShaderBytecode, d.VS.BytecodeLength),
                     Intern(s, d.PS.pShaderBytecode, d.PS.BytecodeLength), Intern(s, d.GS.pShaderBytecode, d.GS.BytecodeLength)};
    if (!n.vs || (d.PS.BytecodeLength && !n.ps) || (d.GS.BytecodeLength && !n.gs)) return false;
    out->reserve(700);
    Writer w{*out};
    w(n.root); w(n.vs); w(n.ps); w(n.gs);
    Fields(w, d);
    w(d.InputLayout.NumElements);
    for (UINT i = 0; i < d.InputLayout.NumElements; ++i) {
        const D3D12_INPUT_ELEMENT_DESC& e = d.InputLayout.pInputElementDescs[i];
        const size_t length = strlen(e.SemanticName);
        if (length > 255) return false;
        w(static_cast<uint8_t>(length));
        out->append(e.SemanticName, length);
        w(e.SemanticIndex); w(e.Format); w(e.InputSlot); w(e.AlignedByteOffset); w(e.InputSlotClass); w(e.InstanceDataStepRate);
    }
    return true;
}

struct Built {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    D3D12_INPUT_ELEMENT_DESC           elements[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT] = {};
    std::string                        names[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
};

// Under the lock. Blobs stay where they are, so the result may be used without it.
bool Build(State& s, const std::string& bytes, Built* b)
{
    Reader r{bytes.data(), bytes.data() + bytes.size()};
    Names  n = {};
    r(n.root); r(n.vs); r(n.ps); r(n.gs);
    Fields(r, b->desc);
    UINT count = 0;
    r(count);
    const size_t known = s.blobs.size();
    if (!r.ok || count > std::size(b->elements) || !n.root || !n.vs || n.root > known || n.vs > known || n.ps > known || n.gs > known) return false;
    for (UINT i = 0; i < count; ++i) {
        D3D12_INPUT_ELEMENT_DESC& e = b->elements[i];
        uint8_t length = 0;
        r(length);
        if (!r.ok || static_cast<size_t>(r.end - r.at) < length) return false;
        b->names[i].assign(r.at, length);
        r.at += length;
        e.SemanticName = b->names[i].c_str();
        r(e.SemanticIndex); r(e.Format); r(e.InputSlot); r(e.AlignedByteOffset); r(e.InputSlotClass); r(e.InstanceDataStepRate);
    }
    if (!r.ok || r.at != r.end) return false;
    b->desc.InputLayout = {count ? b->elements : nullptr, count};

    const auto code = [&s](uint32_t number) {
        return number ? D3D12_SHADER_BYTECODE{s.blobs[number - 1].bytes.data(), s.blobs[number - 1].bytes.size()} : D3D12_SHADER_BYTECODE{};
    };
    b->desc.VS = code(n.vs);
    b->desc.PS = code(n.ps);
    b->desc.GS = code(n.gs);
    Blob& root = s.blobs[n.root - 1];
    if (!root.root) {
        if (FAILED(s.createRoot(s.device, 0, root.bytes.data(), root.bytes.size(), IID_PPV_ARGS(&root.root)))) return false;
        s.roots.emplace(root.root.Get(), n.root);
    }
    b->desc.pRootSignature = root.root.Get();
    return true;
}

// ---------------------------------------------------------------------------------------------------- file
bool Write(State& s, const std::string& bytes)
{
    if (s.file == INVALID_HANDLE_VALUE || bytes.empty()) return true;
    DWORD done = 0;
    const bool room = s.fileSize + bytes.size() <= kMaxFile;
    if (room && WriteFile(s.file, bytes.data(), static_cast<DWORD>(bytes.size()), &done, nullptr) && done == bytes.size()) {
        s.fileSize += bytes.size();
        return true;
    }
    // What was written of it fails its check next time and is cut off there.
    BDX_WARN("Pipeline cache: nothing more is saved (%s)", room ? "write failed" : "file full, the next start begins a new one");
    CloseHandle(s.file);
    s.file = INVALID_HANDLE_VALUE;
    return false;
}

bool WriteMark(State& s, uint32_t type)
{
    std::string mark;
    AppendChunk(mark, type, std::string());
    return Write(s, mark);
}

bool StartOver(State& s)
{
    s.entries.clear();
    s.waiting.clear();
    s.blobs.clear();
    s.blobsByHash.clear();
    s.fileBlobs = s.filePipelines = 0;
    s.fileSize = 0;
    const FileHeader header = {kMagic, kVersion};
    if (SetFilePointer(s.file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER || !SetEndOfFile(s.file)) return false;
    return Write(s, std::string(reinterpret_cast<const char*>(&header), sizeof(header)));
}

bool Load(State& s)
{
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(s.file, &size)) return false;
    if (!size.QuadPart) return StartOver(s);
    // Nearly full: most of it is probably from versions of the shaders that are no longer used.
    if (size.QuadPart > static_cast<LONGLONG>(kMaxFile - (kMaxFile >> 4))) {
        BDX_INFO("Pipeline cache: the file is full, starting a new one");
        return StartOver(s);
    }
    std::string all(static_cast<size_t>(size.QuadPart), '\0');
    DWORD got = 0;
    if (!ReadFile(s.file, &all[0], static_cast<DWORD>(all.size()), &got, nullptr) || got != all.size()) return false;
    FileHeader header = {};
    if (all.size() >= sizeof(header)) memcpy(&header, all.data(), sizeof(header));
    if (header.magic != kMagic || header.version != kVersion) {
        BDX_INFO("Pipeline cache: the file has another format, starting a new one");
        return StartOver(s);
    }
    size_t at = sizeof(header);
    bool   open = false;
    while (all.size() - at >= sizeof(Chunk)) {
        Chunk c;
        memcpy(&c, all.data() + at, sizeof(c));
        const char* const data = all.data() + at + sizeof(c);
        if (c.size > all.size() - at - sizeof(c) || Fnv1a64(data, c.size) != c.hash) break;
        if (c.type == kBlob) {
            const size_t before = s.blobs.size();
            if (!Intern(s, data, c.size) || s.blobs.size() == before) break;  // numbers would no longer fit
            s.blobs.back().inFile = ++s.fileBlobs;
        } else if (c.type == kPipeline) {
            const auto added = s.entries.emplace(std::string(data, c.size), Entry{});
            added.first->second.saved = true;
            if (added.second) { s.waiting.push_back(&*added.first); ++s.filePipelines; }
        } else if (c.type == kStarted || c.type == kFinished) {
            open = c.type == kStarted;
        } else {
            break;
        }
        at += sizeof(c) + c.size;
    }
    if (open) {
        BDX_WARN("Pipeline cache: the last warm-up did not finish, starting a new file");
        return StartOver(s);
    }
    if (s.entries.size() >= kMaxPipelines || s.blobs.size() >= kMaxBlobs) {
        BDX_INFO("Pipeline cache: too many pipelines in the file, starting a new one");
        return StartOver(s);
    }
    if (at != all.size()) BDX_WARN("Pipeline cache: %zu damaged bytes at the end of the file dropped", all.size() - at);
    s.fileSize = at;
    return SetFilePointer(s.file, static_cast<LONG>(at), nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER && SetEndOfFile(s.file);
}

// ---------------------------------------------------------------------------------------------------- warm-up
// False: nothing left.
bool WarmOne(State& s)
{
    Entries::value_type* item = nullptr;
    Built built;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        while (s.nextWaiting < s.waiting.size() && s.waiting[s.nextWaiting]->second.stage != Stage::Waiting) ++s.nextWaiting;
        if (s.nextWaiting == s.waiting.size()) return false;
        item = s.waiting[s.nextWaiting++];
        if (!Build(s, item->first, &built)) {
            item->second.stage = Stage::Failed;
            ++s.broken;
            return true;
        }
        item->second.stage = Stage::Working;
    }
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = s.createPipeline(s.device, &built.desc, IID_PPV_ARGS(&pipeline));
    std::lock_guard<std::mutex> lock(s.mutex);
    if (item->second.stage != Stage::Working) return true;  // a draw could not wait and made its own
    if (FAILED(hr)) {
        item->second.stage = Stage::Failed;
        ++s.broken;
        return true;
    }
    item->second.pipeline = pipeline;
    item->second.stage    = Stage::Ready;
    ++s.warmed;
    return true;
}

void Save(State& s)
{
    std::string bytes;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        bytes.swap(s.unsaved);
    }
    Write(s, bytes);
}

// ---------------------------------------------------------------------------------------------------- predictions
std::wstring Folder()
{
    return GetConfig().backgroundTest ? std::wstring(L"BullyDX12") : GameDirectory() + L"BullyDX12";
}

ULONGLONG AddressSpaceLeft()
{
    MEMORYSTATUSEX m = {};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) ? m.ullAvailVirtual : 0;
}

// One byte per prediction, in a mapped file: what is written there survives the end of the process, however that comes.
bool OpenState(State& s, uint32_t count, uint64_t seed)
{
    const std::wstring path = Folder() + L"\\predicted.state";
    s.stateFile = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s.stateFile == INVALID_HANDLE_VALUE) return false;
    const DWORD size = static_cast<DWORD>(sizeof(StateHeader) + count);
    LARGE_INTEGER had = {};
    if (!GetFileSizeEx(s.stateFile, &had)) return false;
    s.stateMap = CreateFileMappingW(s.stateFile, nullptr, PAGE_READWRITE, 0, size > had.QuadPart ? size : 0, nullptr);
    if (!s.stateMap) return false;
    s.state = static_cast<StateHeader*>(MapViewOfFile(s.stateMap, FILE_MAP_WRITE, 0, 0, size));
    if (!s.state) return false;
    if (s.state->magic != kStateMagic || s.state->count != count || s.state->seed != seed) {
        memset(s.state, 0, size);
        *s.state = {kStateMagic, count, seed};
    }
    return true;
}

void CloseState(State& s)
{
    if (s.state) UnmapViewOfFile(s.state);
    if (s.stateMap) CloseHandle(s.stateMap);
    if (s.stateFile != INVALID_HANDLE_VALUE) CloseHandle(s.stateFile);
    s.state     = nullptr;
    s.stateMap  = nullptr;
    s.stateFile = INVALID_HANDLE_VALUE;
}

// The same chunks as in the other file, but read only and with its own blob numbers. The lock is only held for one at a time.
void LoadPredictions(State& s, size_t limit)
{
    const std::wstring path = Folder() + L"\\predicted.bin";
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        BDX_WARN("Pipeline predictions: %s cannot be opened (error %lu)", Narrow(path).c_str(), GetLastError());
        return;
    }
    LARGE_INTEGER size = {};
    std::string all;
    DWORD got = 0;
    bool read = GetFileSizeEx(file, &size) && size.QuadPart > static_cast<LONGLONG>(sizeof(FileHeader)) && size.QuadPart <= static_cast<LONGLONG>(kMaxPredictedFile);
    if (read) {
        all.resize(static_cast<size_t>(size.QuadPart));
        read = ReadFile(file, &all[0], static_cast<DWORD>(all.size()), &got, nullptr) && got == all.size();
    }
    CloseHandle(file);
    FileHeader header = {};
    if (read) memcpy(&header, all.data(), sizeof(header));
    if (!read || header.magic != kMagic || header.version != kVersion) {
        BDX_WARN("Pipeline predictions: %s cannot be used", Narrow(path).c_str());
        return;
    }
    std::vector<uint32_t> numbers;  // theirs -> ours
    uint32_t place = 0, known = 0;
    size_t at = sizeof(header);
    while (all.size() - at >= sizeof(Chunk) && place < limit && WaitForSingleObject(s.stop, 0) == WAIT_TIMEOUT) {
        Chunk c;
        memcpy(&c, all.data() + at, sizeof(c));
        const char* const data = all.data() + at + sizeof(c);
        if (c.size > all.size() - at - sizeof(c) || Fnv1a64(data, c.size) != c.hash) break;
        at += sizeof(c) + c.size;
        std::lock_guard<std::mutex> lock(s.mutex);
        if (c.type == kBlob) {
            const uint32_t number = Intern(s, data, c.size);
            if (!number) break;
            numbers.push_back(number);
        } else if (c.type == kPipeline && c.size > sizeof(Names)) {
            uint32_t names[4];
            memcpy(names, data, sizeof(names));
            bool fits = true;
            for (uint32_t& n : names) {
                if (n > numbers.size()) fits = false;
                else if (n) n = numbers[n - 1];
            }
            if (!fits) break;
            std::string key(data, c.size);
            key.replace(0, sizeof(names), reinterpret_cast<const char*>(names), sizeof(names));
            ++place;
            const auto added = s.entries.emplace(std::move(key), Entry{});
            if (!added.second) { ++known; continue; }
            added.first->second.predicted = place;
            s.predictions.push_back(&*added.first);
        } else {
            break;
        }
    }
    if (s.predictions.empty()) {
        BDX_INFO("Pipeline predictions: nothing new in %s (%u already known)", Narrow(path).c_str(), known);
        return;
    }
    if (!OpenState(s, static_cast<uint32_t>(kMaxPredicted), Fnv1a64(all.data(), all.size()))) {
        BDX_WARN("Pipeline predictions: no state file (error %lu), not used", GetLastError());
        CloseState(s);
        std::lock_guard<std::mutex> lock(s.mutex);
        s.predictions.clear();  // the entries stay, a draw that needs one compiles it
        return;
    }
    BDX_INFO("Pipeline predictions: %zu to prepare, %u already known, %llu MB of address space left", s.predictions.size(), known, AddressSpaceLeft() >> 20);
}

// False: nothing left, or no room.
bool PrepareOne(State& s)
{
    const ULONGLONG room = AddressSpaceLeft();
    if (room < kRoomToCompile) { s.noRoom = true; return false; }
    Entries::value_type* item = nullptr;
    uint8_t* attempts = nullptr;
    Built built;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        while (s.nextPrediction < s.predictions.size() && s.predictions[s.nextPrediction]->second.stage != Stage::Waiting) ++s.nextPrediction;
        if (s.nextPrediction == s.predictions.size()) return false;
        item = s.predictions[s.nextPrediction++];
        attempts = reinterpret_cast<uint8_t*>(s.state + 1) + item->second.predicted - 1;
        const bool suspect = *attempts >= kMaxAttempts;
        if (suspect || !Build(s, item->first, &built)) {
            item->second.stage = Stage::Failed;
            ++(suspect ? s.suspects : s.refused);
            return true;
        }
        item->second.stage = Stage::Working;
    }
    ++*attempts;
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = s.createPipeline(s.device, &built.desc, IID_PPV_ARGS(&pipeline));
    *attempts = 0;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (item->second.stage != Stage::Working) return true;  // a draw could not wait and made its own
    if (FAILED(hr)) {
        item->second.stage = Stage::Failed;
        ++s.refused;
    } else if (room >= kRoomToHold) {
        item->second.pipeline = pipeline;
        item->second.stage    = Stage::Ready;
        ++s.held;
    } else {
        item->second.stage = Stage::InDriver;
        ++s.released;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------- threads
void OutOfMemory(State& s)
{
    s.off = true;
    BDX_ERROR("Pipeline cache: out of memory, switched off");
}

DWORD WINAPI Worker(void*)
{
    State& s = *g_s;
    try {
        while (WaitForSingleObject(s.stop, 0) == WAIT_TIMEOUT && WarmOne(s)) {}
    } catch (const std::bad_alloc&) {
        OutOfMemory(s);
    }
    if (--s.busy == 0) {
        BDX_INFO("Pipeline cache: %u pipelines ready after %.0f ms, %u could not be created", s.warmed.load(), Ms(Now() - s.started), s.broken.load());
        SetEvent(s.knownDone);
    }
    const HANDLE next[2] = {s.stop, s.predictionsLoaded};
    if (WaitForMultipleObjects(2, next, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 || s.off) return 0;
    ++s.predicting;
    try {
        while (WaitForSingleObject(s.stop, 0) == WAIT_TIMEOUT && PrepareOne(s)) {}
    } catch (const std::bad_alloc&) {
        OutOfMemory(s);
    }
    if (--s.predicting == 0 && !s.predictions.empty())
        BDX_INFO("Pipeline predictions: %u held, %u only in the driver's cache, %u refused, %u skipped after a crash, %.1f s, %llu MB of address space left%s",
                 s.held.load(), s.released.load(), s.refused.load(), s.suspects.load(), Ms(Now() - s.predictionStart) / 1000.0, AddressSpaceLeft() >> 20,
                 s.noRoom ? " (stopped: too little)" : WaitForSingleObject(s.stop, 0) == WAIT_TIMEOUT ? "" : " (interrupted)");
    return 0;
}

DWORD WINAPI Keeper(void*)
{
    State& s = *g_s;
    try {
        WaitForSingleObject(s.knownDone, INFINITE);  // also comes when the game ends: the workers stop after the one they are at
        WriteMark(s, kFinished);
        const int limit = GetConfig().GetInt("Renderer", "PredictedPipelines", 0);
        if (limit > 0 && !s.off) LoadPredictions(s, (std::min)(static_cast<size_t>(limit), kMaxPredicted));
        s.predictionStart = Now();
        if (s.state) SetEvent(s.predictionsLoaded);
        uint32_t reported = 0, reportedUsed = 0;
        ULONGLONG reportAt = 0;
        for (;;) {
            const bool ending = WaitForSingleObject(s.stop, 1000) != WAIT_TIMEOUT;
            Save(s);
            const uint32_t misses = s.misses, used = s.predictedUsed;
            if ((misses != reported || used != reportedUsed) && (ending || GetTickCount64() >= reportAt)) {
                reported = misses;
                reportedUsed = used;
                reportAt = GetTickCount64() + 5000;
                BDX_INFO("Pipeline cache: %u found, %u compiled in play (%.0f ms, %u of them still being warmed), %u passed through", s.hits.load(), misses,
                         Ms(s.missTicks), s.early.load(), s.others.load());
                if (used) BDX_INFO("Pipeline predictions: %u came true (%u of them from the driver's cache), %u held now", used, s.fromDriver.load(), s.held.load());
            }
            if (ending) return 0;
        }
    } catch (const std::bad_alloc&) {
        OutOfMemory(s);
        return 0;
    }
}

// ---------------------------------------------------------------------------------------------------- hooks
// The table is shared with every other device in the process.
bool Ours(State& s, ID3D12Device* device)
{
    if (device == s.device || device == s.alias) return true;
    ComPtr<IUnknown> a, b;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&a))) || FAILED(s.device->QueryInterface(IID_PPV_ARGS(&b))) || a != b) return false;
    s.alias = device;
    return true;
}

HRESULT STDMETHODCALLTYPE HookRoot(ID3D12Device* device, UINT node, const void* data, SIZE_T size, REFIID iid, void** out)
{
    State& s = *g_s;
    if (s.off || !Ours(s, device) || node > 1 || !data || !out) return s.createRoot(device, node, data, size, iid, out);
    try {
        std::lock_guard<std::mutex> lock(s.mutex);
        const uint32_t number = Intern(s, data, size);
        if (number) {
            Blob& blob = s.blobs[number - 1];
            if (!blob.root) {
                const HRESULT hr = s.createRoot(device, 0, data, size, IID_PPV_ARGS(&blob.root));
                if (FAILED(hr)) return hr;
                s.roots.emplace(blob.root.Get(), number);
            }
            return blob.root->QueryInterface(iid, out);
        }
    } catch (const std::bad_alloc&) {
        s.off = true;
        BDX_ERROR("Pipeline cache: out of memory, switched off");
    }
    return s.createRoot(device, node, data, size, iid, out);
}

HRESULT STDMETHODCALLTYPE HookPipeline(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    State& s = *g_s;
    if (s.off || !Ours(s, device) || !desc || !out) return s.createPipeline(device, desc, iid, out);
    pace::Join(pace::Role::Runtime);  // D3D9On12 asks from the runtime's own thread
    try {
        Entries::value_type* item = nullptr;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            std::string key;
            if (Describe(s, *desc, &key)) {
                const auto found = s.entries.find(key);
                if (found != s.entries.end()) {
                    item = &*found;
                    if (item->second.predicted && !item->second.saved) ++s.predictedUsed;
                    QueuePipeline(s, *item);
                    if (item->second.stage == Stage::Ready) {
                        ++s.hits;
                        return item->second.pipeline->QueryInterface(iid, out);
                    }
                    // Not waited for: that thread has a low priority, and the driver may well finish this one first.
                    if (item->second.stage == Stage::InDriver) ++s.fromDriver;
                    else if (item->second.stage != Stage::Failed) ++s.early;
                    item->second.stage = Stage::Failed;  // until the one below exists
                } else if (s.filePipelines < kMaxPipelines) {
                    item = &*s.entries.emplace(std::move(key), Entry{}).first;
                    item->second.stage = Stage::Failed;
                    QueuePipeline(s, *item);  // right away; should it fail to compile, the warm-up will skip it
                }
            }
        }
        if (!item) {
            ++s.others;
            return s.createPipeline(device, desc, iid, out);
        }
        const long long start = Now();
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = s.createPipeline(device, desc, IID_PPV_ARGS(&pipeline));
        s.missTicks += Now() - start;
        ++s.misses;
        if (FAILED(hr)) return hr;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            item->second.pipeline = pipeline;
            item->second.stage    = Stage::Ready;
        }
        return pipeline->QueryInterface(iid, out);
    } catch (const std::bad_alloc&) {
        s.off = true;
        BDX_ERROR("Pipeline cache: out of memory, switched off");
    }
    return s.createPipeline(device, desc, iid, out);
}

bool PatchEntry(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    VirtualProtect(entry, sizeof(void*), old, &old);
    return true;
}

}

void Install(ID3D12Device* device)
{
    if (g_s || !device || GetConfig().GetInt("Renderer", "PipelineCache", 0) == 0) return;
    g_s = new State;
    State& s = *g_s;
    s.device  = device;
    s.started = Now();
    void** const table = *reinterpret_cast<void***>(device);
    s.createPipeline = reinterpret_cast<PFN_CreatePipeline>(table[kSlotPipeline]);
    s.createRoot     = reinterpret_cast<PFN_CreateRoot>(table[kSlotRoot]);
    s.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.knownDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.predictionsLoaded = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s.stop || !s.knownDone || !s.predictionsLoaded) { s.off = true; BDX_ERROR("Pipeline cache: no event (error %lu), not used", GetLastError()); return; }

    const std::wstring folder = Folder();
    CreateDirectoryW(folder.c_str(), nullptr);  // if this fails, so does the next step
    const std::wstring path = folder + L"\\pipelines.bin";
    s.file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s.file == INVALID_HANDLE_VALUE) {
        BDX_WARN("Pipeline cache: %s cannot be opened (error %lu), pipelines are only kept until the game ends", Narrow(path).c_str(), GetLastError());
    } else if (!Load(s) || !WriteMark(s, kStarted)) {
        BDX_WARN("Pipeline cache: %s cannot be used (error %lu), pipelines are only kept until the game ends", Narrow(path).c_str(), GetLastError());
        if (s.file != INVALID_HANDLE_VALUE) CloseHandle(s.file);
        s.file = INVALID_HANDLE_VALUE;
        s.entries.clear();
        s.waiting.clear();
    }
    BDX_INFO("Pipeline cache: %zu pipelines, %zu shaders and root signatures in %s", s.entries.size(), s.blobs.size(), Narrow(path).c_str());

    if (!PatchEntry(&table[kSlotRoot], reinterpret_cast<void*>(&HookRoot)) || !PatchEntry(&table[kSlotPipeline], reinterpret_cast<void*>(&HookPipeline))) {
        s.off = true;
        BDX_ERROR("Pipeline cache: the device's table cannot be changed (error %lu), not used", GetLastError());
    }
    s.busy = kThreads;
    for (UINT i = 0; i <= kKeeper; ++i) {
        s.threads[i] = CreateThread(nullptr, 0, i == kKeeper ? &Keeper : &Worker, nullptr, CREATE_SUSPENDED, nullptr);
        if (!s.threads[i]) { if (i != kKeeper && --s.busy == 0) SetEvent(s.knownDone); BDX_WARN("Pipeline cache: a thread could not be started (error %lu)", GetLastError()); continue; }
        SetThreadPriority(s.threads[i], THREAD_PRIORITY_BELOW_NORMAL);
        ResumeThread(s.threads[i]);
    }
}

void Shutdown()
{
    if (!g_s || !g_s->stop) return;
    State& s = *g_s;
    s.off = true;  // the hooks stay, and pass everything on
    SetEvent(s.stop);
    for (HANDLE& t : s.threads) {
        if (!t) continue;
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        t = nullptr;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    CloseState(s);
    s.predictions.clear();
    if (s.file != INVALID_HANDLE_VALUE) CloseHandle(s.file);
    s.file = INVALID_HANDLE_VALUE;
    s.waiting.clear();
    s.entries.clear();
    s.roots.clear();
    s.blobs.clear();
    s.blobsByHash.clear();
}

}
