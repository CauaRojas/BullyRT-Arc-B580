#pragma once
#include "Common.h"

namespace bdx12::stallwatch {

// [Renderer] StallLog = 1: ten times a second, write who used the processors to stalls.csv: every process of the machine
// by name (the busiest few), and the busiest threads of this one. For finding stalls only: asking Windows for the list
// takes time too (column query_ms), so leave it off otherwise. The file stays on this machine.
void Start();
void Shutdown();

}
