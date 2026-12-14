#pragma once

#include "ZenRender/Pipeline/PipelineWarmup.h"
#include "ZenFoundation/Templates/NameID.h"

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
namespace zen::rc
{
class RenderDevice;
struct VoxelGISettings;

// Render-owner requests. Poll the same entry until it finishes before advancing.
struct ScenePipelineWarmup
{
    enum class Type
    {
        Compute,
        ForwardBlend,
        ForwardTransmission
    };

    NameID program;
    Type   type{Type::Compute};

    PipelinePreparationResult TryPrepare(RenderDevice& device) const;
};

HeapVector<ScenePipelineWarmup> GetScenePipelineWarmups(const RenderDevice& device, const VoxelGISettings& settings);
} // namespace zen::rc
#endif
