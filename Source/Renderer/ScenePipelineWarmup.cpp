#include "ZenRender/Renderer/ScenePipelineWarmup.h"

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
#    include "ZenRender/Features/ForwardFeature.h"
#    include "ZenRender/Pipeline/PipelineBatch.h"
#    include "ZenRender/Features/GI/HybridGIRenderer.h"
#    include "ZenRender/Features/GI/VoxelGIRenderer.h"
#    include "ZenRender/Runtime/RenderDevice.h"
#    include "ZenRender/Scene/SceneResources.h"

namespace zen::rc
{
HeapVector<ScenePipelineWarmup> GetScenePipelineWarmups(const RenderDevice& device, const VoxelGISettings& settings)
{
    using Type = ScenePipelineWarmup::Type;
    HeapVector<ScenePipelineWarmup> requests;
    const RHIGPUInfo&               gpu  = device.GetGPUInfo();
    const uint32_t                  bits = gpu.supportBufferInt64Atomics ? 64u : 32u;
    const char*                     wave = gpu.supportComputeSubgroupReduction ? "Wave" : "";
    const bool hardware = settings.rayProvider == VoxelGISettings::RayProvider::Hardware && settings.rayTracingPipeline
                       && gpu.rayQuery.IsUsable() && SupportsHybridRayTracingPipeline(gpu);
    // These are the expensive stock variants selected by material transmission at scene load.
    // Leave debug passes, other GI tiers and uncommon draw layouts to demand creation.
    if (settings.screenProbeGI && hardware)
    {
        for (RayTransmissionMode mode : {RayTransmissionMode::Binary, RayTransmissionMode::Thin, RayTransmissionMode::Volume})
        {
            const size_t start  = requests.size();
            const char*  suffix = RayTransmissionShaderSuffix(mode);
            if (settings.worldRadianceCache)
            {
                requests.push_back({NameID(fmt::format("WorldCacheShade{}{}{}SP", suffix, wave, bits))});
                requests.push_back({NameID(fmt::format("WorldCacheShadeFinal{}{}{}SP", suffix, wave, bits))});
            }
            requests.push_back({NameID(fmt::format("ScreenProbeShadeMiss{}{}SP", suffix, bits))});
            requests.push_back({NameID(fmt::format("GlossyShadeHits{}{}SP", suffix, bits))});
            requests.push_back({NameID(fmt::format("GlossyBounceQuery{}{}SP", suffix, bits))});
            requests.push_back({NameID(fmt::format("GlossyUncoveredQuery{}{}SP", suffix, bits))});
            if (settings.rtShadows)
            {
                const NameID full  = MaterialUVShaderName(NameID(fmt::format("ForwardHardwareShadows{}SP", suffix)), 2u);
                const NameID basic = MaterialUVShaderName(NameID(fmt::format("ForwardHardwareShadows{}BasicSP", suffix)), 2u);
                requests.push_back({full, Type::ForwardBlend});
                requests.push_back({full, Type::ForwardTransmission});
                requests.push_back({basic, Type::ForwardBlend});
            }
            if (device.GetRHI().GetDeviceDesc().PipelineTracing())
            {
                for (size_t i = start; i < requests.size(); ++i)
                {
                    ZEN_LOG_INFO("Pipeline stock program={} transmission={} state={}", requests[i].program.CStr(),
                                 *suffix ? suffix : "Volume", int(requests[i].type));
                }
            }
        }
    }
    return requests;
}

PipelinePreparationResult ScenePipelineWarmup::TryPrepare(RenderDevice& device, PipelineBatch* batch) const
{
    PipelinePreparationResult result;
    const ShaderProgram*      source  = device.GetShaderProgramManager().RequestShaderProgram(program);
    RHIShader*                shader  = source ? source->GetShader() : nullptr;
    RDGContext&               context = device.GetRDGContext();
    if (shader && batch && type == Type::Compute)
    {
        batch->Add(*shader, false);
        result.status = PipelinePreparationStatus::ePending;
    }
    else if (shader && type == Type::Compute)
    {
        result = context.TryPreparePipeline(RHIComputePipelineCreateInfo{shader});
    }
    else if (shader)
    {
        result = ForwardFeature::TryPrepareTransparency(context, shader, type == Type::ForwardTransmission, batch);
    }
    return result;
}
} // namespace zen::rc
#endif
