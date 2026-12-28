#pragma once
#include "Common.h"

// Where the GPU was when the device was lost, for removed.txt. Costs three small GPU writes per command list of ours and a few
// counters; nothing waits and nothing is flushed.
//
// Our lists run in one queue with those of D3D9On12. Each of ours writes its number into memory that belongs to this process
// and so outlives the device: when the GPU came to it, when everything before it was finished, and when it was finished itself.
// That tells which of our lists, or which stretch of the game's own drawing between two of them, the GPU did not get through.
// The last frames are listed too: what was made, loaded ahead and let go of, and how far the GPU was.
//
// [Renderer] GpuTrace: 1 on (default). 0 off: no GPU writes, no report.
namespace bdx12::gputrace {

enum class Count { Created, Preloaded, Released, Unwrapped, Lists, kNumber };

void Install(ID3D12Device* device);
void Shutdown();  // the GPU must be done, or have lost the device
bool On();

void Add(Count what, uint32_t n = 1);
// Our own lists. Begin returns the number that Run and the GPU go by, 0 when off.
uint32_t Begin(ID3D12GraphicsCommandList* list, const char* who);
void     End(ID3D12GraphicsCommandList* list, uint32_t number);
void     Run(uint32_t number, uint64_t fenceValue);
// Once per frame, by whoever presents.
void Frame(uint64_t frame, uint64_t signaled, uint64_t completed);

std::string Describe();

}
