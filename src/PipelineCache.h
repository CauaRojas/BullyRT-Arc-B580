#pragma once
#include "Common.h"

// D3D9On12 compiles a pipeline on the runtime's thread at the first draw that needs it, and the frame waits. Here the
// descriptions of all pipelines ever used are kept in a file. The next start creates them on background threads while the
// game loads, and the draw then gets the finished object. The file holds no driver output, only what the runtime asked for.
//
// [Renderer] PipelineCache = 1: on. A pipeline is only handed out when its complete description is the same, byte for byte.
//
// That does not help in a room nobody has been in. BullyDX12\predicted.bin lists the pipelines that rooms can still ask for:
// every shader of the game in the states its material was seen with, converted offline the way D3D9On12 does it.
// [Renderer] PredictedPipelines = N: after the known ones, prepare the first N of those as well. 0: off.
namespace bdx12::pipelines {

// Before anything else creates pipelines or root signatures on the device.
void Install(ID3D12Device* device);
void Shutdown();

}
