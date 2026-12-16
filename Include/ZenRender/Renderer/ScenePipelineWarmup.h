#pragma once

#include "ZenRender/Pipeline/PipelineWarmup.h"
#include "ZenFoundation/Templates/NameID.h"

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
namespace zen::rc
{
class RenderDevice;
class PipelineBatch;
struct VoxelGISettings;

// A stock request can be added to a batch or polled directly for the serial control.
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

    PipelinePreparationResult TryPrepare(RenderDevice& device, PipelineBatch* batch = nullptr) const;
};

HeapVector<ScenePipelineWarmup> GetScenePipelineWarmups(const RenderDevice& device, const VoxelGISettings& settings);
} // namespace zen::rc
#endif
