// Native Apex Neural Rendering Frame Generation (ANR FG) built-in D3D12 compute generator.
// Used when no external proprietary nvngx_dlssg.dll is specified, performing motion-compensated
// bidirectional optical flow interpolation, depth-aware disocclusion handling, and crisp UI compositing.
#pragma once

#include <memory>
#include <string>

#include "record/replay/generator.h"

namespace replay {

std::unique_ptr<FgGenerator> MakeAnrFgGenerator(const std::string& label, std::string& error);

}  // namespace replay
