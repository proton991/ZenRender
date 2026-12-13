#pragma once
#include "ZenRender/Runtime/ShaderProgram.h"

namespace zen::rc
{
// Select stock variants before loading programs separately, including calibration passes.
void ConfigureShaderVariants(RenderDevice& device, bool hybridHitStream = false);

// The same policy selects the shader modules and the layout of secondary-hit attributes.
bool UsesHybridHitStream(const RenderDevice& device);

// Configure variants and register all stock scene and GI programs supported by this device.
bool BuildShaderPrograms(RenderDevice& device, bool hybridHitStream = false);
} // namespace zen::rc
