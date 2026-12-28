#pragma once
#include "Common.h"

// What happens when the GPU or its driver gives the D3D12 device up. Nothing brings that device back: D3D9On12 sits on one that
// we made, so its Reset fails too, and the game then draws with render targets it does not have and crashes.
// The first sign is reported once, as an error in the log and in removed.txt: the reason, the state of the heap pool, memory, DRED.
//
// [Renderer] OnDeviceRemoved: 0 only reports. 1 reports and holds: the game is told D3DERR_DEVICELOST, for which it skips its
// frames, and nothing is drawn or submitted any more. 2 (default) does the same and ends the process when the report is on the
// disk; its exit code is the reason (0x887A0005..0x887A0020).
// [Renderer] Dred: 0 off (default). 1 page faults. 2 also breadcrumbs, how far each command list got; costs some speed.
namespace bdx12::removed {

void Prepare();  // before the device is made
void Watch(ID3D12Device* device);
void Stop();

// True from the first sign on.
bool Lost();
// Lost, and the device is to be left alone (OnDeviceRemoved is not 0).
bool Holding();
bool Tracing();  // Dred is on: names are worth giving

// A call failed. Asks the device whether it is gone, and reports it if so.
void Failed(const char* where, HRESULT hr);

std::string Describe(const D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT& output);
std::string Describe(const D3D12_DRED_PAGE_FAULT_OUTPUT& output);

}
