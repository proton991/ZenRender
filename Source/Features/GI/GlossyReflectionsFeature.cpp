#include "ZenRender/Features/GI/GIFeatures.h"
#include "ZenRender/Features/GI/HybridGIRenderer.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Scene/SceneResources.h"
#include "ZenRender/Features/Shared/ScreenProbeGI.h"

namespace zen::rc
{
RenderFeatureType GlossyReflectionsFeature::Type()
{
    return MakeSceneFeature<GlossyReflectionsFeature>(
        "GlossyReflections", {RenderPort::Host<GIGather>("gather"), RenderPort::Host<ScreenProbeLighting>("probes")},
        {RenderPort::Host<GlossyLighting>("glossy")});
}

bool GlossyReflectionsFeature::Build(RenderBuild& build)
{
    const GIGather*            gather = build.Input<GIGather>("gather");
    const ScreenProbeLighting* probes = build.Input<ScreenProbeLighting>("probes");
    const bool                 valid  = gather && probes;
    if (valid)
    {
        glossy = Record(build.Graph(), *gather, *probes);
    }
    return valid && build.Output("glossy", glossy);
}

GlossyLighting GlossyReflectionsFeature::Record(RenderGraph& graph, const GIGather& gather, const ScreenProbeLighting& probes)
{
    GlossyLighting result;
    if (probes.specular)
    {
        HybridGIRenderer&         hybrid   = *gather.hybrid;
        GlossyReflections&        history  = gather.probes->m_glossy;
        VoxelGIRenderer&          voxelGI  = *gather.radiance.gi;
        SceneResources&           scene    = *hybrid.m_scene;
        const WorldRadianceCache& cache    = hybrid.m_worldCache;
        const HybridReceivers     receiver = hybrid.Receivers();
        const bool                reset    = gather.probeReset;
        // Probe sources integrate the compact lights per pixel. Mirror receivers
        // still trace the full sky. Rough receivers trace the residual.
        const bool             residualEnvironment       = gather.probes->m_uniforms.residualEnvironment != 0u;
        const bool             sampleRoughReceivers      = gather.probes->m_pixelHistory[0].reflectionColor != nullptr;
        RDGResourceManager&    resources                 = *graph.GetResourceManager();
        const VoxelGISettings& settings                  = voxelGI.GetSettings();
        history.m_sceneRevision[history.m_current]       = scene.GetGeometryRevision() + scene.GetSurfaceRevision()
                                                         + scene.GetLightingRevision() + scene.GetEnvironmentRevision();
        history.m_residualEnvironment[history.m_current] = residualEnvironment;
        uint32_t historyState                            = 0u;
        if (history.m_valid && !reset
            && history.m_residualEnvironment[history.m_current] == history.m_residualEnvironment[1u - history.m_current])
        {
            historyState =
                history.m_sceneRevision[history.m_current] == history.m_sceneRevision[1u - history.m_current] ? 1u : 2u;
        }
        history.m_uniforms.extent =
            glm::uvec4(history.m_extent, historyState | (residualEnvironment ? 4u : 0u) | (sampleRoughReceivers ? 8u : 0u), 0u);
        history.m_uniforms.control =
            Vec4(settings.temporal ? 1 : 0, settings.filter ? 1 : 0, float(ZEN_GLOSSY_ROUGHNESS_LIMIT), .06f);
        const Vec4              clip0  = receiver.uniforms.reconstruction.inverseViewProjection * Vec4(0.0f, 0.0f, 0.5f, 1.0f);
        const Vec4              clip1  = receiver.uniforms.reconstruction.inverseViewProjection * Vec4(0.0f, 1.0f, 0.5f, 1.0f);
        const Vec3              world0 = Vec3(clip0) / std::max(std::abs(clip0.w), 1e-6f);
        const Vec3              world1 = Vec3(clip1) / std::max(std::abs(clip1.w), 1e-6f);
        const float             halfHeight  = glm::length(world1 - world0);
        const SceneUniformData& sceneData   = *reinterpret_cast<const SceneUniformData*>(scene.GetIndirectSceneUniformData());
        const bool              perspective = sceneData.viewPos.w >= 0.5f;
        float                   projScale   = 0.0f;
        if (!perspective)
        {
            projScale = 0.5f * float(history.m_extent.y) / std::max(halfHeight, 1e-4f);
        }
        else
        {
            const float tanHalfFov = halfHeight / std::max(glm::length(world0 - Vec3(sceneData.viewPos)), 1e-4f);
            projScale              = 0.5f * float(history.m_extent.y) / glm::clamp(tanHalfFov, 0.1f, 4.0f);
        }
        const RHIGPUInfo& gpu = history.m_device->GetGPUInfo();
        const uint64_t    pixelListBytes =
            uint64_t(receiver.uniforms.resolution.x) * receiver.uniforms.resolution.y * sizeof(uint32_t);
        const bool                hardware = voxelGI.UsesRayTracingPipeline();
        const RDGContentGuarantee rawRead =
            hardware ? RDGContentGuarantee::eConsumeProducedElements : RDGContentGuarantee::eNone;
        // Compact coordinates use 16 bits per axis. The query and field shaders
        // both support a full-resolution dispatch when the list cannot fit.
        result.indirectUncovered = pixelListBytes != 0 && pixelListBytes <= gpu.maxStorageBufferRange
                                && receiver.uniforms.resolution.x <= 65536u && receiver.uniforms.resolution.y <= 65536u;
        history.m_uniforms.projection =
            Vec4(projScale, perspective ? 1.0f : 0.0f, result.indirectUncovered ? 1.0f : 0.0f, hardware ? 32.0f : 64.0f);
        RDGBufferDesc desc;
        desc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
        desc.name                = "glossy_raw";
        desc.size                = uint64_t(history.m_extent.x) * history.m_extent.y * 32u;
        result.raw               = resources.CreateBuffer(desc);
        desc.name                = "glossy_repaired";
        const RDGBuffer repaired = resources.CreateBuffer(desc);
        desc.name                = "glossy_filtered";
        result.filtered          = resources.CreateBuffer(desc);
        RDGBufferDesc argsDesc;
        argsDesc.name = "glossy_uncovered_args";
        argsDesc.size = sizeof(glm::uvec4);
        argsDesc.usageFlags.SetFlags(RHIBufferUsageFlagBits::eStorageBuffer, RHIBufferUsageFlagBits::eIndirectBuffer);
        result.uncoveredArgs = resources.CreateBuffer(argsDesc);
        RDGBufferDesc pixelsDesc;
        pixelsDesc.name = "glossy_uncovered_pixels";
        pixelsDesc.size = result.indirectUncovered ? pixelListBytes : sizeof(uint32_t);
        pixelsDesc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
        result.uncoveredPixels    = resources.CreateBuffer(pixelsDesc);
        const glm::uvec2 tileGrid = (history.m_extent + glm::uvec2(7u)) / 8u;
        RDGBufferDesc    tileMaskDesc;
        tileMaskDesc.name = "glossy_tile_mask";
        tileMaskDesc.size = std::max<uint64_t>(1u, uint64_t(tileGrid.x) * tileGrid.y) * sizeof(uint32_t);
        tileMaskDesc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
        const RDGBuffer tileMask = resources.CreateBuffer(tileMaskDesc);
        result.sourceLights      = probes.sourceLights;
        if (hardware)
        {
            argsDesc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
            argsDesc.name                          = "glossy_shade_args";
            result.shadeArgs                       = resources.CreateBuffer(argsDesc);
            argsDesc.name                          = "glossy_bounce_args";
            result.bounceArgs                      = resources.CreateBuffer(argsDesc);
            const RDGBuffer            resetSource = resources.ImportBuffer(history.m_indirectReset);
            RDGTransferPassCmdRecorder initialize  = graph.AddTransferPass("GlossyResetArgs");
            initialize.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute)
                .CopyBuffer(resetSource, result.shadeArgs, {0, 0, sizeof(glm::uvec4)})
                .CopyBuffer(resetSource, result.bounceArgs, {0, 0, sizeof(glm::uvec4)});
        }
        history.RecordTrace(graph, voxelGI, scene, cache, receiver, result, {});
        RDGComputePassDesc temporal;
        temporal.SetShaderProgramName("GlossyTemporalSP");
        temporal.SetPassTag("GlossyTemporal");
        temporal.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        history.Bind(temporal, receiver, scene);
        temporal.BindStorageBuffer("GlossyRaw", result.raw, rawRead);
        temporal.BindStorageBuffer("GlossyTileMask", tileMask, RDGContentGuarantee::eFullWrite);
        history.Dispatch(graph, std::move(temporal), history.m_extent);
        // Bound lag on rough reflections. A sharp reflection retains the edges of its reflected scene.
        // On settled stationary views where every rough pixel has reached kGlossyHistoryFrames, GlossyClamp is a no-op.
        const bool stationaryStep = historyState == 1u && receiver.uniforms.resolution.w != 0u && settings.temporal
                                 && receiver.uniforms.reflection.x != 0u && receiver.uniforms.reflection.y != 0u
                                 && receiver.uniforms.rejection.y > 0.0f;
        history.m_nextStationaryFrames =
            stationaryStep ? std::min(history.m_stationaryFrames + 1u, GlossyReflections::kGlossyHistoryFrames) : 0u;
        if (settings.temporal && !(stationaryStep && history.m_stationaryFrames >= GlossyReflections::kGlossyHistoryFrames))
        {
            RDGComputePassDesc clamp;
            clamp.SetShaderProgramName("GlossyClampSP");
            clamp.SetPassTag("GlossyClamp");
            clamp.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
            history.Bind(clamp, receiver, scene);
            history.Dispatch(graph, std::move(clamp), history.m_extent);
        }
        for (uint32_t filterPass : {1u, 2u})
        {
            RDGComputePassDesc filter;
            filter.SetShaderProgramName(filterPass == 1u ? "GlossyFilterHorizontalSP" : "GlossyFilterVerticalSP");
            filter.SetPassTag(filterPass == 1u ? "GlossyHistoryFix" : "GlossySpatial");
            filter.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
            history.Bind(filter, receiver, scene, filterPass);
            filter.BindStorageBuffer("GlossyRaw", result.raw, rawRead);
            filter.BindStorageBuffer("GlossyTileMask", tileMask);
            if (filterPass == 1u)
            {
                voxelGI.BindLightingInputs(filter, true);
                voxelGI.BindSecondaryBRDF(filter);
                history.BindSourceLights(filter, result);
                filter.BindStorageBuffer("GlossyOutput", repaired, RDGContentGuarantee::eFullWrite);
            }
            else
            {
                filter.BindStorageBuffer("GlossyFiltered", repaired);
                filter.BindStorageBuffer("GlossyOutput", result.filtered, RDGContentGuarantee::eFullWrite);
                filter.BindStorageBuffer("GlossyUncoveredArgs", result.uncoveredArgs, RDGContentGuarantee::eFullWrite);
            }
            const glm::uvec2 groupExtent =
                filterPass == 1u ? glm::uvec2(ZEN_GLOSSY_HORIZONTAL_GROUP_WIDTH, 1u) : glm::uvec2(8u, 8u);
            history.Dispatch(graph, std::move(filter), history.m_extent, groupExtent);
        }
        history.m_recorded = true;
    }
    return result;
}
void GlossyReflections::BindReceiver(RDGPassDescBase&       pass,
                                     const HybridReceivers& receiver,
                                     const SceneResources&  scene,
                                     uint32_t               passParameter) const
{
    receiver.Bind(pass);
    pass.BindSampledTexture("receiverAlbedo", receiver.sampler, receiver.surfaces.albedo);
    Uniforms uniforms = m_uniforms;
    uniforms.extent.w = passParameter;
    pass.BindValue("uGlossyData", uniforms);
    pass.BindValue("uSceneData", scene.GetIndirectSceneUniformData(), sizeof(SceneUniformData));
}

void GlossyReflections::Bind(RDGPassDescBase&       pass,
                             const HybridReceivers& receiver,
                             const SceneResources&  scene,
                             uint32_t               passParameter) const
{
    BindReceiver(pass, receiver, scene, passParameter);
    pass.BindStorageBuffer("GlossyCurrent", m_history[m_current]);
    pass.BindStorageBuffer("GlossyPrevious", m_history[1u - m_current]);
}
void GlossyReflections::BindGather(RDGPassDescBase& pass, const GlossyLighting& glossy, bool roughOnly) const
{
    pass.BindValue("uGlossyData", m_uniforms);
    pass.BindStorageBuffer("GlossyCurrent", m_history[m_current]);
    pass.BindStorageBuffer("GlossyPrevious", m_history[1u - m_current]);
    if (!roughOnly)
    {
        pass.BindStorageBuffer("GlossyFiltered", glossy.filtered);
    }
    pass.BindStorageBuffer("GlossyUncoveredArgs", glossy.uncoveredArgs);
    pass.BindStorageBuffer("GlossyUncoveredPixels", glossy.uncoveredPixels, RDGContentGuarantee::eProducedElements);
}
void GlossyReflections::Dispatch(RenderGraph& graph, RDGComputePassDesc&& pass, glm::uvec2 extent, glm::uvec2 groupExtent) const
{
    const glm::uvec2 groups = (extent + groupExtent - glm::uvec2(1u)) / groupExtent;
    graph.AddComputePass(std::move(pass)).RecordPassCommands([groups](RDGPassCmdEncoder& encoder) {
        encoder.Dispatch(groups.x, groups.y, 1);
    });
}
void GlossyReflections::BindSourceLights(RDGPassDescBase& pass, const GlossyLighting& glossy) const
{
    if (glossy.sourceLights)
    {
        pass.BindStorageBuffer("ScreenProbeSourceLights", glossy.sourceLights);
    }
    else
    {
        // With residual environment sampling disabled the shader skips this binding.
        // Use the read-only history already bound to the pass, leaving raw observations independent.
        pass.BindStorageBuffer("ScreenProbeSourceLights", m_history[1u - m_current]);
    }
}

void GlossyReflections::BindTrace(RDGPassDescBase&          pass,
                                  VoxelGIRenderer&          voxelGI,
                                  SceneResources&           scene,
                                  const WorldRadianceCache& cache,
                                  const HybridReceivers&    receiver,
                                  const GlossyLighting&     glossy,
                                  RDGTexture                specular) const
{
    const bool hardware = voxelGI.UsesRayTracingPipeline();
    cache.Bind(pass);
    if (specular)
    {
        BindReceiver(pass, receiver, scene, 0u);
        pass.BindStorageImage("probeSpecular", specular);
        pass.BindStorageBuffer("GlossyUncoveredArgs", glossy.uncoveredArgs);
        pass.BindStorageBuffer("GlossyUncoveredPixels", glossy.uncoveredPixels, RDGContentGuarantee::eConsumeProducedElements);
    }
    else
    {
        Bind(pass, receiver, scene);
        pass.BindStorageBuffer("GlossyRaw", glossy.raw,
                               hardware ? RDGContentGuarantee::eProducedElements : RDGContentGuarantee::eFullWrite);
    }
    if (hardware)
    {
        voxelGI.BindHardwareRayInputs(pass, false, true);
        voxelGI.BindLightingInputs(pass, true);
        voxelGI.BindEnvironmentSamplingInputs(pass);
        voxelGI.BindSecondaryBRDF(pass);
        const EnvTexture& env = scene.GetEnvTexture();
        pass.BindSampledTexture("envIrradianceMap", env.pIrradianceSampler, env.pIrradiance->GetDefaultView());
        BindSourceLights(pass, glossy);
    }
    else
    {
        voxelGI.BindNativeFieldInputs(pass, true);
    }
}

void GlossyReflections::RecordTrace(RenderGraph&              graph,
                                    VoxelGIRenderer&          voxelGI,
                                    SceneResources&           scene,
                                    const WorldRadianceCache& cache,
                                    const HybridReceivers&    receiver,
                                    const GlossyLighting&     glossy,
                                    RDGTexture                specular) const
{
    const uint32_t bits = m_device->GetGPUInfo().supportBufferInt64Atomics ? 64u : 32u;
    if (!specular && voxelGI.UsesRayTracingPipeline())
    {
        RDGResourceManager& resources = *graph.GetResourceManager();
        const char*         suffix    = RayTransmissionShaderSuffix(scene.GetRayTransmissionMode());
        const uint64_t      cellCount = uint64_t(m_extent.x) * m_extent.y;
        RDGBufferDesc       hitDesc;
        hitDesc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
        hitDesc.name                = "glossy_primary_hits";
        hitDesc.size                = cellCount * 32u;
        const RDGBuffer primaryHits = resources.CreateBuffer(hitDesc);
        hitDesc.name                = "glossy_direct_hits";
        hitDesc.size                = cellCount * 16u;
        const RDGBuffer directHits  = resources.CreateBuffer(hitDesc);
        hitDesc.name                = "glossy_shade_list";
        hitDesc.size                = cellCount * sizeof(uint32_t);
        const RDGBuffer shadeList   = resources.CreateBuffer(hitDesc);
        hitDesc.name                = "glossy_bounce_list";
        hitDesc.size                = cellCount * sizeof(uint32_t);
        const RDGBuffer bounceList  = resources.CreateBuffer(hitDesc);

        const RDGBuffer shadeArgs   = glossy.shadeArgs;
        const RDGBuffer bounceArgs  = glossy.bounceArgs;

        RDGRayTracingPassDesc traceHits;
        traceHits.SetShaderProgramName(NameID(fmt::format("GlossyTraceHits{}SP", bits)));
        traceHits.SetPassTag("GlossyTraceHits");
        traceHits.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        Bind(traceHits, receiver, scene);
        cache.Bind(traceHits);
        voxelGI.BindHardwareRayInputs(traceHits, false);
        voxelGI.BindLightingInputs(traceHits, true);
        voxelGI.BindEnvironmentSamplingInputs(traceHits);
        // Trace, shade and bounce together initialize both vec4s per cell. A primary miss
        // can emit the first value here while shading a direct hit emits the second later.
        traceHits.BindStorageBuffer("GlossyRaw", glossy.raw, RDGContentGuarantee::eProducedElements);
        traceHits.BindStorageBuffer("GlossyPrimaryHits", primaryHits, RDGContentGuarantee::eProducedElements);
        traceHits.BindStorageBuffer("GlossyDirectHits", directHits, RDGContentGuarantee::eProducedElements);
        traceHits.BindStorageBuffer("GlossyShadeArgs", shadeArgs);
        traceHits.BindStorageBuffer("GlossyShadeList", shadeList, RDGContentGuarantee::eProducedElements);
        traceHits.BindStorageBuffer("GlossyBounceArgs", bounceArgs);
        traceHits.BindStorageBuffer("GlossyBounceList", bounceList, RDGContentGuarantee::eProducedElements);
        SetHybridRayTracingGroups(traceHits, 1);
        const glm::uvec2 traceExtent = m_extent;
        graph.AddRayTracingPass(std::move(traceHits)).RecordPassCommands([traceExtent](RDGPassCmdEncoder& encoder) {
            encoder.TraceRays(traceExtent.x, traceExtent.y, 1);
        });

        RDGComputePassDesc shadeHits;
        shadeHits.SetShaderProgramName(NameID(fmt::format("GlossyShadeHits{}{}SP", suffix, bits)));
        shadeHits.SetPassTag("GlossyShadeHits");
        shadeHits.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        Bind(shadeHits, receiver, scene);
        cache.Bind(shadeHits);
        voxelGI.BindHardwareRayInputs(shadeHits, false, true);
        voxelGI.BindLightingInputs(shadeHits, true);
        voxelGI.BindEnvironmentSamplingInputs(shadeHits);
        voxelGI.BindSecondaryBRDF(shadeHits);
        BindSourceLights(shadeHits, glossy);
        shadeHits.BindStorageBuffer("GlossyRaw", glossy.raw, RDGContentGuarantee::eProducedElements);
        shadeHits.BindStorageBuffer("GlossyPrimaryHits", primaryHits, RDGContentGuarantee::eConsumeProducedElements);
        shadeHits.BindStorageBuffer("GlossyDirectHits", directHits, RDGContentGuarantee::eConsumeProducedElements);
        shadeHits.BindStorageBuffer("GlossyShadeArgs", shadeArgs);
        shadeHits.BindStorageBuffer("GlossyShadeList", shadeList, RDGContentGuarantee::eConsumeProducedElements);
        shadeHits.BindStorageBuffer("GlossyBounceArgs", bounceArgs);
        shadeHits.BindStorageBuffer("GlossyBounceList", bounceList, RDGContentGuarantee::eProducedElements);
        shadeHits.UseIndirectBuffer(shadeArgs);
        graph.AddComputePass(std::move(shadeHits)).RecordPassCommands([shadeArgs](RDGPassCmdEncoder& encoder) {
            encoder.DispatchIndirect(shadeArgs, 0);
        });

        RDGComputePassDesc bounce;
        bounce.SetShaderProgramName(NameID(fmt::format("GlossyBounceQuery{}{}SP", suffix, bits)));
        bounce.SetPassTag("GlossyBounce");
        bounce.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        BindTrace(bounce, voxelGI, scene, cache, receiver, glossy, {});
        bounce.BindStorageBuffer("GlossyPrimaryHits", primaryHits, RDGContentGuarantee::eConsumeProducedElements);
        bounce.BindStorageBuffer("GlossyDirectHits", directHits, RDGContentGuarantee::eConsumeProducedElements);
        bounce.BindStorageBuffer("GlossyBounceArgs", bounceArgs);
        bounce.BindStorageBuffer("GlossyBounceList", bounceList, RDGContentGuarantee::eConsumeProducedElements);
        bounce.UseIndirectBuffer(bounceArgs);
        graph.AddComputePass(std::move(bounce)).RecordPassCommands([bounceArgs](RDGPassCmdEncoder& encoder) {
            encoder.DispatchIndirect(bounceArgs, 0);
        });
    }
    else
    {
        // The uncovered list includes mirror edges. Each invocation owns a whole pixel,
        // including any coverage samples, so no intermediate hit queue can overflow.
        const char*        stage       = specular ? "GlossyUncovered" : "GlossyTrace";
        const glm::uvec2   extent      = specular ? glm::uvec2(receiver.uniforms.resolution) : m_extent;
        const bool         useIndirect = bool(specular) && glossy.indirectUncovered;
        RDGComputePassDesc trace;
        if (voxelGI.UsesRayTracingPipeline())
        {
            const char* suffix = RayTransmissionShaderSuffix(scene.GetRayTransmissionMode());
            trace.SetShaderProgramName(NameID(fmt::format("GlossyUncoveredQuery{}{}SP", suffix, bits)));
        }
        else
        {
            trace.SetShaderProgramName(NameID(fmt::format("{}Field{}SP", stage, bits)));
        }
        trace.SetPassTag(stage);
        BindTrace(trace, voxelGI, scene, cache, receiver, glossy, specular);
        if (useIndirect)
        {
            trace.UseIndirectBuffer(glossy.uncoveredArgs);
            const RDGBuffer args = glossy.uncoveredArgs;
            graph.AddComputePass(std::move(trace)).RecordPassCommands([args](RDGPassCmdEncoder& encoder) {
                encoder.DispatchIndirect(args, 0);
            });
        }
        else
        {
            const glm::uvec2 groupExtent = voxelGI.UsesRayTracingPipeline() ? glm::uvec2(32u, 1u) : glm::uvec2(8u);
            Dispatch(graph, std::move(trace), extent, groupExtent);
        }
    }
}

} // namespace zen::rc
