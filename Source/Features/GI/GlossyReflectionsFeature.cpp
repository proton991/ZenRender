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
        const Vec4              clip0  = receiver.uniforms.reconstruction.inverseViewProjection * Vec4(0.0f, 0.0f, 0.5f, 1.0f);
        const Vec4              clip1  = receiver.uniforms.reconstruction.inverseViewProjection * Vec4(0.0f, 1.0f, 0.5f, 1.0f);
        const Vec3              world0 = Vec3(clip0) / std::max(std::abs(clip0.w), 1e-6f);
        const Vec3              world1 = Vec3(clip1) / std::max(std::abs(clip1.w), 1e-6f);
        const float             halfHeight  = glm::length(world1 - world0);
        const SceneUniformData& sceneData   = *reinterpret_cast<const SceneUniformData*>(scene.GetIndirectSceneUniformData());
        const bool              perspective = sceneData.viewPos.w >= 0.5f;
        // A perspective turn reprojects history, but the outgoing direction at a fixed surface
        // only changes when the eye moves. Orthographic views use the camera direction instead.
        const Vec3 viewDirection(sceneData.lightInfo.y, sceneData.lightInfo.z, sceneData.lightInfo.w);
        const bool sameDirections = receiver.uniforms.previousViewPosition == sceneData.viewPos
                                 && (perspective || Vec3(receiver.uniforms.previousViewDirection) == viewDirection);
        const bool reuseHistory   = settings.temporal && historyState != 0u && receiver.uniforms.reflection.y != 0u;
        history.m_uniforms.extent =
            glm::uvec4(history.m_extent, historyState | (residualEnvironment ? 4u : 0u) | (sampleRoughReceivers ? 8u : 0u),
                       sameDirections ? 1u : 0u);
        history.m_uniforms.control =
            Vec4(reuseHistory ? 1 : 0, settings.filter ? 1 : 0, float(ZEN_GLOSSY_ROUGHNESS_LIMIT), .06f);
        float projScale = 0.0f;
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
        desc.name       = "glossy_raw";
        desc.size       = uint64_t(history.m_extent.x) * history.m_extent.y * 32u;
        result.raw      = resources.CreateBuffer(desc);
        desc.name       = "glossy_filtered";
        result.filtered = resources.CreateBuffer(desc);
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
        history.RecordTrace(graph, voxelGI, scene, cache, receiver, probes, result, {});
        RDGComputePassDesc temporal;
        temporal.SetShaderProgramName("GlossyTemporalSP");
        temporal.SetPassTag("GlossyTemporal");
        temporal.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        history.BindReceiver(temporal, receiver, scene);
        RHIBuffer* const current = history.m_history[history.m_current];
        temporal.BindStorageBuffer("GlossyCurrent", current, RDGContentGuarantee::eFullWrite);
        temporal.BindStorageBuffer("GlossyPrevious", history.m_history[1u - history.m_current]);
        temporal.BindStorageBuffer("GlossyRaw", result.raw, rawRead);
        temporal.BindStorageBuffer("GlossyTileMask", tileMask, RDGContentGuarantee::eFullWrite);
        history.Dispatch(graph, std::move(temporal), history.m_extent);
        // Even without parallax a newly visible surface can have an isolated bright observation.
        // Only a held receiver image lets the entire neighborhood mature together.
        const bool     held = reuseHistory && historyState == 1u && sameDirections && receiver.uniforms.resolution.w != 0u;
        const uint32_t heldFrames                     = held ? history.m_stationaryFrames[1u - history.m_current] : 0u;
        history.m_stationaryFrames[history.m_current] = held ? std::min(heldFrames + 1u, ZEN_GLOSSY_HISTORY_FRAMES) : 0u;
        if (settings.temporal && receiver.uniforms.rejection.y > 0.0f && heldFrames < ZEN_GLOSSY_HISTORY_FRAMES)
        {
            RDGComputePassDesc clamp;
            clamp.SetShaderProgramName("GlossyClampSP");
            clamp.SetPassTag("GlossyClamp");
            clamp.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
            history.BindReceiver(clamp, receiver, scene);
            clamp.BindStorageBuffer("GlossyCurrent", current);
            history.Dispatch(graph, std::move(clamp), history.m_extent);
        }

        // Resolving the sky residual and direct term is required even without spatial filtering.
        desc.name                   = "glossy_horizontal";
        const RDGBuffer    resolved = settings.filter ? resources.CreateBuffer(desc) : result.filtered;
        RDGComputePassDesc horizontal;
        horizontal.SetShaderProgramName("GlossyFilterHorizontalSP");
        horizontal.SetPassTag(settings.filter ? "GlossyFilterHorizontal" : "GlossyResolve");
        horizontal.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        history.BindReceiver(horizontal, receiver, scene);
        horizontal.BindStorageBuffer("GlossyCurrent", current);
        horizontal.BindStorageBuffer("GlossyRaw", result.raw, rawRead);
        horizontal.BindStorageBuffer("GlossyTileMask", tileMask);
        voxelGI.BindLightingInputs(horizontal, true);
        voxelGI.BindSecondaryBRDF(horizontal);
        history.BindSourceLights(horizontal, result);
        horizontal.BindStorageBuffer("GlossyUncoveredArgs", result.uncoveredArgs, RDGContentGuarantee::eFullWrite);
        horizontal.BindStorageBuffer("GlossyOutput", resolved,
                                     settings.filter ? RDGContentGuarantee::eProducedElements
                                                     : RDGContentGuarantee::eFullWrite);
        history.Dispatch(graph, std::move(horizontal), history.m_extent, glm::uvec2(ZEN_GLOSSY_HORIZONTAL_GROUP_WIDTH, 1u));
        if (settings.filter)
        {
            // The horizontal mask covers the vertical footprint. Inactive rows remain unwritten.
            RDGComputePassDesc vertical;
            vertical.SetShaderProgramName("GlossyFilterVerticalSP");
            vertical.SetPassTag("GlossyFilterVertical");
            vertical.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
            history.BindReceiver(vertical, receiver, scene);
            vertical.BindStorageBuffer("GlossyCurrent", current);
            vertical.BindStorageBuffer("GlossyRaw", result.raw, rawRead);
            vertical.BindStorageBuffer("GlossyTileMask", tileMask);
            vertical.BindStorageBuffer("GlossyFiltered", resolved, RDGContentGuarantee::eConsumeProducedElements);
            vertical.BindStorageBuffer("GlossyOutput", result.filtered, RDGContentGuarantee::eFullWrite);
            history.Dispatch(graph, std::move(vertical), history.m_extent);
        }
        history.m_recorded = true;
    }
    return result;
}
void GlossyReflections::BindReceiver(RDGPassDescBase& pass, const HybridReceivers& receiver, const SceneResources& scene) const
{
    receiver.Bind(pass);
    pass.BindSampledTexture("receiverAlbedo", receiver.sampler, receiver.surfaces.albedo);
    pass.BindValue("uGlossyData", m_uniforms);
    pass.BindValue("uSceneData", scene.GetIndirectSceneUniformData(), sizeof(SceneUniformData));
}

void GlossyReflections::BindGather(RDGPassDescBase& pass, const GlossyLighting& glossy, bool roughOnly) const
{
    pass.BindValue("uGlossyData", m_uniforms);
    pass.BindStorageBuffer("GlossyCurrent", m_history[m_current]);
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
        // Use the initialized read-only history as the descriptor fallback.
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
    BindReceiver(pass, receiver, scene);
    if (specular)
    {
        pass.BindStorageImage("probeSpecular", specular);
        pass.BindStorageBuffer("GlossyUncoveredArgs", glossy.uncoveredArgs);
        pass.BindStorageBuffer("GlossyUncoveredPixels", glossy.uncoveredPixels, RDGContentGuarantee::eConsumeProducedElements);
    }
    else
    {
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

void GlossyReflections::RecordTrace(RenderGraph&               graph,
                                    VoxelGIRenderer&           voxelGI,
                                    SceneResources&            scene,
                                    const WorldRadianceCache&  cache,
                                    const HybridReceivers&     receiver,
                                    const ScreenProbeLighting& probes,
                                    const GlossyLighting&      glossy,
                                    RDGTexture                 specular) const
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

        const RDGBuffer shadeArgs   = probes.glossyShadeArgs;
        const RDGBuffer bounceArgs  = probes.glossyBounceArgs;

        RDGRayTracingPassDesc traceHits;
        traceHits.SetShaderProgramName(NameID(fmt::format("GlossyTraceHits{}SP", bits)));
        traceHits.SetPassTag("GlossyTraceHits");
        traceHits.SetQueuePreference(RDGQueuePreference::ePreferAsyncCompute);
        BindReceiver(traceHits, receiver, scene);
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
        BindReceiver(shadeHits, receiver, scene);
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
