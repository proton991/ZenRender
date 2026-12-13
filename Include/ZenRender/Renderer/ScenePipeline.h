#pragma once
#include "ZenRender/Renderer/RenderPipeline.h"

namespace zen::rc
{
// The same definition and feature metadata drive native rendering and editor assets.
bool CreateScenePipeline(RenderPipeline& pipeline);
} // namespace zen::rc
