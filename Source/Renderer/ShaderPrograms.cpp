#include "ZenRender/Renderer/ShaderPrograms.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Scene/SceneDefs.h"
#include "ZenRender/Features/SceneCulling.h"
#include "ZenRender/Features/ForwardDepthSort.h"
#include "ZenRender/Features/ForwardGPUDraws.h"
#include "ZenFoundation/Memory/Memory.h"
#include "ZenFoundation/Utils/Errors.h"
#include "ShaderVariants.h"
#include <algorithm>

namespace zen::rc
{
namespace
{
struct StockShaderVariants
{
    const RenderDevice& device;
    bool                hybridHitStream;

    void operator()(std::string& path, bool allowInvocationReorder) const;
};

// The generated manifest includes the combined variants. Match each subsequent
// suffix against the module selected by the preceding one.
void StockShaderVariants::operator()(std::string& path, bool allowInvocationReorder) const
{
    const RHIGPUInfo&                gpu     = device.GetGPUInfo();
    const RHIShaderInvocationReorder reorder = gpu.rayTracing.invocationReorder;
    if (allowInvocationReorder && reorder != RHIShaderInvocationReorder::eNone
        && std::ranges::find(kInvocationReorderShaderFiles, path) != std::end(kInvocationReorderShaderFiles))
    {
        path.insert(path.size() - 4u, reorder == RHIShaderInvocationReorder::eEXT ? ".ser_ext" : ".ser_nv");
    }
    if (hybridHitStream && std::ranges::find(kHitStreamShaderFiles, path) != std::end(kHitStreamShaderFiles))
    {
        path.insert(path.size() - 4u, ".stream");
    }
    if (gpu.rayQuery.opacityMicromap
        && std::ranges::find(kOpacityMicromapShaderFiles, path) != std::end(kOpacityMicromapShaderFiles))
    {
        path.insert(path.size() - 4u, ".omm");
    }
}

void StoreMaterialUVPrograms(ShaderProgramManager&                                  manager,
                             RenderDevice*                                          device,
                             NameID                                                 name,
                             const char*                                            vertex,
                             const char*                                            fragment,
                             const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {})
{
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(device, name, vertex, fragment, constants));
    HashMap<uint32_t, RHIShaderSpecializationValue> compactConstants(constants);
    compactConstants.emplace(7u, uint32_t(2));
    manager.StoreProgram(ZEN_NEW()
                             HybridGraphicsSP(device, MaterialUVShaderName(name, 2u), vertex, fragment, compactConstants));
}

void StoreForwardMaterialPrograms(ShaderProgramManager&                                  manager,
                                  RenderDevice*                                          device,
                                  const char*                                            name,
                                  const char*                                            fragment,
                                  const HashMap<uint32_t, RHIShaderSpecializationValue>& extraConstants = {})
{
    StoreMaterialUVPrograms(manager, device, name, "SceneRenderer/offscreen.vert.spv", fragment, extraConstants);
    std::string basicName(name);
    basicName.insert(basicName.size() - 2u, "Basic");
    HashMap<uint32_t, RHIShaderSpecializationValue> constants(extraConstants);
    constants.emplace(0u, true);
    StoreMaterialUVPrograms(manager, device, NameID(basicName), "SceneRenderer/offscreen.vert.spv", fragment, constants);
    if (SupportsForwardGPUDraws(device->GetGPUInfo(), 1))
    {
        basicName.insert(basicName.size() - 2u, "GPU");
        std::string gpuFragment(fragment);
        gpuFragment.insert(gpuFragment.size() - 4u, ".gpu");
        StoreMaterialUVPrograms(manager, device, NameID(basicName), "SceneRenderer/offscreen_forward_gpu.vert.spv",
                                gpuFragment.c_str(), constants);
    }
}

void StoreForwardRayShadowPrograms(ShaderProgramManager& manager, RenderDevice* device, const char* name, const char* fragment)
{
    const HashMap<uint32_t, RHIShaderSpecializationValue> binaryBlockers{{8u, false}, {9u, false}};
    const HashMap<uint32_t, RHIShaderSpecializationValue> thinBlockers{{9u, false}};
    StoreForwardMaterialPrograms(manager, device, name, fragment);
    std::string binaryName(name);
    binaryName.insert(binaryName.size() - 2u, "Binary");
    StoreForwardMaterialPrograms(manager, device, binaryName.c_str(), fragment, binaryBlockers);
    std::string thinName(name);
    thinName.insert(thinName.size() - 2u, "Thin");
    StoreForwardMaterialPrograms(manager, device, thinName.c_str(), fragment, thinBlockers);
}

// Both names use one SPIR-V module. The capture specialization reserves the
// larger exact accumulator only when that pipeline is selected.
void StoreGuideTracePrograms(ShaderProgramManager& manager,
                             RenderDevice*         device,
                             std::string           name,
                             const std::string&    path,
                             bool                  guide = true)
{
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(device, NameID(name), path));
    if (guide)
    {
        name.insert(name.size() - 2u, "Exact");
        const HashMap<uint32_t, RHIShaderSpecializationValue> constants{{0u, true}};
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(device, NameID(name), path, constants));
    }
}

void StoreRayGuidePrograms(ShaderProgramManager&                       manager,
                           RenderDevice*                               device,
                           std::string                                 name,
                           const HeapVector<ShaderProgram::StageFile>& modules,
                           bool                                        guide)
{
    manager.StoreProgram(ZEN_NEW() RayTracingFileSP(device, NameID(name), modules));
    if (guide)
    {
        name.insert(name.size() - 2u, "Exact");
        const HashMap<uint32_t, RHIShaderSpecializationValue> constants{{0u, true}};
        manager.StoreProgram(ZEN_NEW() RayTracingFileSP(device, NameID(name), modules, true, constants));
    }
}

void RegisterBuiltInPrograms(RenderDevice* pRenderDevice)
{
    ShaderProgramManager& manager           = pRenderDevice->GetShaderProgramManager();
    const char*           debugShaders[][2] = {{"RenderDebug2DSP", "SceneRenderer/debug_2d.frag.spv"},
                                               {"RenderDebugArraySP", "SceneRenderer/debug_array.frag.spv"},
                                               {"RenderDebugVolumeSP", "SceneRenderer/debug_volume.frag.spv"},
                                               {"RenderDebugNormalSP", "SceneRenderer/debug_normal.frag.spv"},
                                               {"HybridDebugSP", "SceneRenderer/debug_hybrid.frag.spv"}};
    for (const char* const(&shader)[2] : debugShaders)
    {
        manager.StoreProgram(ZEN_NEW()
                                 HybridGraphicsSP(pRenderDevice, shader[0], "SceneRenderer/deferred.vert.spv", shader[1]));
    }

    const glm::uvec3 volumeGroupSize = ResolveVoxelVolumeWorkgroupSize(pRenderDevice->GetGPUInfo());

    const HashMap<uint32_t, RHIShaderSpecializationValue> volumeConstants{
        {ZEN_VOXEL_VOLUME_GROUP_X_ID, static_cast<int>(volumeGroupSize.x)},
        {ZEN_VOXEL_VOLUME_GROUP_Y_ID, static_cast<int>(volumeGroupSize.y)},
        {ZEN_VOXEL_VOLUME_GROUP_Z_ID, static_cast<int>(volumeGroupSize.z)}};

    ZEN_LOG_INFO("Voxel volume workgroup: {}x{}x{} (device invocation limit {})", volumeGroupSize.x, volumeGroupSize.y,
                 volumeGroupSize.z, pRenderDevice->GetGPUInfo().maxComputeWorkGroupInvocations);

    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "CaptureLuminanceSP", "SceneRenderer/capture_luminance.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "CaptureFrameSP", "SceneRenderer/capture_frame.comp.spv"));
    if (SupportsForwardDepthSort(pRenderDevice->GetGPUInfo(), 1))
    {
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ForwardHiZSP", "SceneRenderer/transparency_hiz.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "ForwardCullSP", "SceneRenderer/transparency_cull.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "ForwardPrefixSP", "SceneRenderer/transparency_prefix.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ForwardDepthKeysSP", "SceneRenderer/transparency_depth_keys.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "ForwardEmitSP", "SceneRenderer/transparency_emit.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ForwardSortHistogramSP",
                                                     "SceneRenderer/transparency_radix_histogram.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ForwardSortScanSP", "SceneRenderer/transparency_scan_groups.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ForwardSortScatterSP",
                                                     "SceneRenderer/transparency_radix_scatter.comp.spv"));
    }

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "CaptureVoxelBufferSP", "VoxelGI/capture_buffer.comp.spv"));

    const char* fieldPrograms[][2] = {
        {"DistanceFieldSnapshotSP", "distance_field_snapshot"},
        {"DistanceFieldSnapshotVerticesSP", "distance_field_snapshot_vertices"},
        {"DistanceFieldClearSP", "distance_field_clear"},
        {"DistanceFieldRetainSP", "distance_field_retain"},
        {"DistanceFieldRecycleSP", "distance_field_recycle"},
        {"DistanceFieldBatchClearSP", "distance_field_batch_clear"},
        {"DistanceFieldJobsSP", "distance_field_jobs"},
        {"DistanceFieldCoverageSP", "distance_field_coverage"},
        {"DistanceFieldPrepareSP", "distance_field_prepare"},
        {"DistanceFieldAdvanceSP", "distance_field_advance"},
        {"DistanceFieldCountSP", "distance_field_count"},
        {"DistanceFieldScanSP", "distance_field_scan"},
        {"DistanceFieldScanSumsSP", "distance_field_scan_sums"},
        {"DistanceFieldAllocateSP", "distance_field_allocate"},
        {"DistanceFieldCompactSP", "distance_field_compact"},
        {"DistanceFieldEmitSP", "distance_field_emit"},
        {"DistanceFieldHierarchySP", "distance_field_hierarchy"},
    };
    for (const char* const(&program)[2] : fieldPrograms)
    {
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, program[0], std::string("VoxelGI/") + program[1] + ".comp.spv"));
    }

    StoreMaterialUVPrograms(manager, pRenderDevice, "HybridReceiverSP", "SceneRenderer/receiver.vert.spv",
                            "SceneRenderer/receiver.frag.spv");
    StoreMaterialUVPrograms(manager, pRenderDevice, "HybridReceiverMaskedSP", "SceneRenderer/receiver.vert.spv",
                            "SceneRenderer/receiver_masked.frag.spv");
    if (SupportsHybridGBufferCulling(pRenderDevice->GetGPUInfo()))
    {
        StoreMaterialUVPrograms(manager, pRenderDevice, "HybridReceiverIndirectSP", "SceneRenderer/receiver_indirect.vert.spv",
                                "SceneRenderer/receiver_indirect.frag.spv");
        StoreMaterialUVPrograms(manager, pRenderDevice, "HybridReceiverMaskedIndirectSP",
                                "SceneRenderer/receiver_indirect.vert.spv", "SceneRenderer/receiver_masked_indirect.frag.spv");
    }
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHybridGISP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/hybrid_gi.frag.spv"));
    // Also exports each receiver's exact shadow-map results for resting decals.
    manager.StoreProgram(ZEN_NEW()
                             HybridGraphicsSP(pRenderDevice, "DeferredHybridGIVisibilitySP", "SceneRenderer/deferred.vert.spv",
                                              "SceneRenderer/hybrid_gi_visibility.frag.spv"));
    StoreForwardMaterialPrograms(manager, pRenderDevice, "ForwardHybridGISP", "SceneRenderer/forward_material_hybrid.frag.spv");
    manager.StoreProgram(ZEN_NEW()
                             HybridGraphicsSP(pRenderDevice, "ForwardBackgroundDepthSP", "SceneRenderer/deferred.vert.spv",
                                              "SceneRenderer/forward_background_depth.frag.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "CaptureHybridEnvironmentSP", "VoxelGI/capture_environment.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridDownsampleSP", "VoxelGI/hybrid_downsample.comp.spv"));
    // Footprint receivers: the reduced texel's shading normal and roughness describe its whole pixel block.
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "HybridDownsampleFootprintSP", "VoxelGI/hybrid_downsample.comp.spv",
                                           HashMap<uint32_t, RHIShaderSpecializationValue>{{1u, true}}));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridReconstructSP", "VoxelGI/hybrid_reconstruct.comp.spv"));
    // Pixel gather's traced reflection sky: the preblur adds it to the hit radiance, and the output keeps the
    // signed difference from the material's environment term. Both need sky light.
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "GIDenoisePreblurSpecularSkySP",
                                                 "VoxelGI/gi_denoise_preblur.comp.spv",
                                                 HashMap<uint32_t, RHIShaderSpecializationValue>{{1u, true}, {2u, true}}));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridSpecularDifferenceSP", "VoxelGI/hybrid_specular_difference.comp.spv"));
    for (bool skyLight : {true, false})
    {
        const char*                                           suffix = skyLight ? "" : "NoSky";
        const HashMap<uint32_t, RHIShaderSpecializationValue> constants{{1u, skyLight}};
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoisePreblur{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_preblur.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseStabilize{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_stabilize.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseTemporal{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_temporal.comp.spv", constants));
        for (uint32_t bits : {32u, 64u})
        {
            if (bits == 32u || pRenderDevice->GetGPUInfo().supportBufferInt64Atomics)
            {
                for (bool validation : {false, true})
                {
                    for (bool antiLag : {false, true})
                    {
                        for (bool bicubic : {false, true})
                        {
                            manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                                pRenderDevice,
                                NameID(fmt::format("GIDenoiseTemporal{}{}{}YoungSeed{}{}SP", validation ? "Validation" : "",
                                                   antiLag ? "AntiLag" : "", bicubic ? "Bicubic" : "", bits, suffix)),
                                fmt::format("VoxelGI/gi_denoise_temporal{}{}{}.comp.seed{}.spv",
                                            validation ? "_validation" : "", antiLag ? "_antilag" : "",
                                            bicubic ? "_bicubic" : "", bits),
                                constants));
                        }
                    }
                }
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GIDenoiseTemporalAntiLagBicubicSeed{}{}SP", bits, suffix)),
                    fmt::format("VoxelGI/gi_denoise_temporal_antilag_bicubic_seed{}.comp.spv", bits), constants));
            }
        }
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseAntiFirefly{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_anti_firefly.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseHistoryFix{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_history_fix.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseTemporalValidation{}SP", suffix)),
                                               "VoxelGI/gi_denoise_temporal_validation.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseHistoryFixValidation{}SP", suffix)),
                                               "VoxelGI/gi_denoise_history_fix_validation.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GIDenoiseTemporalBicubic{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_temporal_bicubic.comp.spv", constants));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice,
                                                     NameID(fmt::format("GIDenoiseTemporalValidationBicubic{}SP", suffix)),
                                                     "VoxelGI/gi_denoise_temporal_validation_bicubic.comp.spv", constants));
        for (bool validation : {false, true})
        {
            const char* diagnostic   = validation ? "Validation" : "";
            const char* temporalFile = validation ? "VoxelGI/gi_denoise_temporal_validation_antilag.comp.spv"
                                                  : "VoxelGI/gi_denoise_temporal_antilag.comp.spv";
            const char* repairFile   = validation ? "VoxelGI/gi_denoise_history_fix_validation_antilag.comp.spv"
                                                  : "VoxelGI/gi_denoise_history_fix_antilag.comp.spv";
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                pRenderDevice, NameID(fmt::format("GIDenoiseTemporal{}AntiLag{}SP", diagnostic, suffix)), temporalFile,
                constants));
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                pRenderDevice, NameID(fmt::format("GIDenoiseTemporal{}AntiLagBicubic{}SP", diagnostic, suffix)),
                validation ? "VoxelGI/gi_denoise_temporal_validation_antilag_bicubic.comp.spv"
                           : "VoxelGI/gi_denoise_temporal_antilag_bicubic.comp.spv",
                constants));
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                pRenderDevice, NameID(fmt::format("GIDenoiseHistoryFix{}AntiLag{}SP", diagnostic, suffix)), repairFile,
                constants));
            for (bool antiLag : {false, true})
            {
                // Anti-firefly limits young texels to their brightest matching neighbour.
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice,
                    NameID(fmt::format("GIDenoiseHistoryFix{}{}AntiFirefly{}SP", diagnostic, antiLag ? "AntiLag" : "", suffix)),
                    fmt::format("VoxelGI/gi_denoise_history_fix{}{}_antifirefly.comp.spv", validation ? "_validation" : "",
                                antiLag ? "_antilag" : ""),
                    constants));
            }
        }
        if (!skyLight)
        {
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridReconstructNoSkySP",
                                                         "VoxelGI/hybrid_reconstruct.comp.spv", constants));
        }
        for (uint32_t iteration = 0; iteration < 3; ++iteration)
        {
            HashMap<uint32_t, RHIShaderSpecializationValue> spatialConstants(constants);
            spatialConstants.emplace(0u, uint32_t(1u << iteration));
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice,
                                                         NameID(fmt::format("GIDenoiseAtrous{}{}SP", iteration, suffix)),
                                                         "VoxelGI/gi_denoise_atrous.comp.spv", spatialConstants));
        }
    }
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "GIDenoiseDebugSP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/debug_gi_denoise.frag.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridCaptureValidationSP", "VoxelGI/hybrid_capture_validation.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridCaptureSP", "VoxelGI/hybrid_capture.comp.spv"));
    StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceFieldYoungSP", "VoxelGI/hybrid_trace_field_young.comp.spv");
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceNoGuideFieldYoungSP",
                                                 "VoxelGI/hybrid_trace_noguide_field_young.comp.spv"));
    // Compute GI traces the distance field (DistanceFieldScene); trace variants without Field are HW RT only.
    StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceFieldSP", "VoxelGI/hybrid_trace_field.comp.spv");
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceNoGuideFieldSP", "VoxelGI/hybrid_trace_noguide_field.comp.spv"));
    StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceCountsFieldSP", "VoxelGI/hybrid_trace_counts_field.comp.spv");
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelSkyIrradianceFieldSP",
                                                 "VoxelGI/sky_irradiance_field.comp.spv", volumeConstants));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelSkyIrradianceFieldCountsSP",
                                                 "VoxelGI/sky_irradiance_field_counts.comp.spv", volumeConstants));
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "EnvironmentColumnsSP", "VoxelGI/environment_columns.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "EnvironmentRowsSP", "VoxelGI/environment_rows.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "EnvironmentTilesSP", "VoxelGI/environment_tiles.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeFilterVerticalSP", "VoxelGI/screen_probe_filter_vertical.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSpreadSP", "VoxelGI/screen_probe_spread.comp.spv"));
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "ScreenProbeHistorySP", "VoxelGI/screen_probe_history.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistorySP", "VoxelGI/screen_probe_gather_history.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistoryRoughSP",
                                                 "VoxelGI/screen_probe_gather_history_rough.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistoryTilesSP",
                                                 "VoxelGI/screen_probe_gather_history_tiles.comp.spv"));
    const char* probeStages[] = {"Clear",  "Place",    "Proposal",     "Integrate",    "Filter",
                                 "Gather", "Specular", "ClearDiffuse", "GatherDiffuse"};
    const char* probeFiles[]  = {"clear",  "place",    "proposal",      "integrate",     "filter",
                                 "gather", "specular", "clear_diffuse", "gather_diffuse"};
    for (uint32_t stage = 0; stage < std::size(probeStages); ++stage)
    {
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbe{}SP", probeStages[stage])),
                                               fmt::format("VoxelGI/screen_probe_{}.comp.spv", probeFiles[stage]).c_str()));
    }
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeAdaptiveSP", "VoxelGI/screen_probe_place.comp.spv", {{0u, true}}));
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "WorldCacheInitializeSP", "VoxelGI/world_cache_initialize.comp.spv"));
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "WorldCacheLightingSP", "VoxelGI/world_cache_lighting.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyClearSP", "VoxelGI/glossy_reflection_clear.comp.spv"));
    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "GlossyTemporalSP", "VoxelGI/glossy_reflection_temporal.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyClampSP", "VoxelGI/glossy_reflection_clamp.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyFilterHorizontalSP",
                                                 "VoxelGI/glossy_reflection_filter_horizontal.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyFilterVerticalSP", "VoxelGI/glossy_reflection_filter_vertical.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyEdgeCombineSP", "VoxelGI/glossy_reflection_edge_combine.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSpecularHitsSP", "VoxelGI/screen_probe_specular_hits.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSpecularFilterSP", "VoxelGI/screen_probe_specular_filter.comp.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "WorldCacheDisplaySP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/debug_world_cache.frag.spv"));
    const HashMap<uint32_t, RHIShaderSpecializationValue> binaryBlockers{{8u, false}, {9u, false}};
    const HashMap<uint32_t, RHIShaderSpecializationValue> thinBlockers{{9u, false}};
    for (uint32_t bits : {32u, 64u})
    {
        if (bits == 32u || pRenderDevice->GetGPUInfo().supportBufferInt64Atomics)
        {
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("WorldCacheCapture{}SP", bits)),
                                                         fmt::format("VoxelGI/world_cache_capture{}.comp.spv", bits)));
            manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeCapture{}SP", bits)),
                                                         bits == 32u ? "VoxelGI/screen_probe_capture.comp.spv"
                                                                     : "VoxelGI/screen_probe_capture64.comp.spv"));
            for (bool noGuide : {false, true})
            {
                for (bool young : {false, true})
                {
                    StoreGuideTracePrograms(
                        manager, pRenderDevice,
                        fmt::format("WorldCacheTraceField{}{}{}SP", noGuide ? "NoGuide" : "", young ? "Young" : "", bits),
                        fmt::format("VoxelGI/hybrid_trace{}_field{}.comp.world{}.spv", noGuide ? "_noguide" : "",
                                    young ? "_young" : "", bits),
                        !noGuide);
                }
            }
            const char* worldStages[] = {"Start", "Resolve", "Debug"};
            const char* worldFiles[]  = {"start", "resolve", "debug"};
            for (uint32_t stage = 0; stage < std::size(worldStages); ++stage)
            {
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("WorldCache{}{}SP", worldStages[stage], bits)),
                                            fmt::format("VoxelGI/world_cache_{}{}.comp.spv", worldFiles[stage], bits).c_str()));
            }
            const bool wave = pRenderDevice->GetGPUInfo().supportComputeSubgroupReduction;
            for (bool field : {false, true})
            {
                if (field || SupportsHybridRayTracingPipeline(pRenderDevice->GetGPUInfo()))
                {
                    const NameID program(
                        fmt::format("WorldCacheShade{}{}{}SP", field ? "Field" : "", wave ? "Wave" : "", bits));
                    const std::string file = fmt::format("VoxelGI/world_cache_shade{}{}{}.comp.spv", field ? "_field" : "",
                                                         wave ? "_wave" : "", bits);
                    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, program, file.c_str()));
                    if (!field)
                    {
                        const NameID binaryProgram(fmt::format("WorldCacheShadeBinary{}{}SP", wave ? "Wave" : "", bits));
                        manager.StoreProgram(ZEN_NEW()
                                                 ComputeFileSP(pRenderDevice, binaryProgram, file.c_str(), binaryBlockers));
                        const NameID thinProgram(fmt::format("WorldCacheShadeThin{}{}SP", wave ? "Wave" : "", bits));
                        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, thinProgram, file, thinBlockers));
                    }
                }
            }
            manager.StoreProgram(ZEN_NEW()
                                     ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeTraceField{}SP", bits)),
                                                   fmt::format("VoxelGI/screen_probe_trace_field{}.comp.spv", bits).c_str()));
            manager.StoreProgram(
                ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GlossyTraceField{}SP", bits)),
                                        fmt::format("VoxelGI/glossy_reflection_trace_field{}.comp.spv", bits).c_str()));
            manager.StoreProgram(
                ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GlossyUncoveredField{}SP", bits)),
                                        fmt::format("VoxelGI/glossy_reflection_uncovered_field{}.comp.spv", bits).c_str()));
        }
    }
    if (SupportsHybridRayTracingPipeline(pRenderDevice->GetGPUInfo()))
    {
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeProposalHitsSP", "VoxelGI/screen_probe_proposal_hits.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeIntegrateHitsSP",
                                                     "VoxelGI/screen_probe_integrate_hits.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourceSetupSP", "VoxelGI/screen_probe_sources_setup.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourcesCoarseSP",
                                                     "VoxelGI/screen_probe_sources_coarse.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "ScreenProbeSourcesSP", "VoxelGI/screen_probe_sources.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourcesThinSP",
                                                     "VoxelGI/screen_probe_sources.comp.spv", thinBlockers));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourcesCoarseThinSP",
                                                     "VoxelGI/screen_probe_sources_coarse.comp.spv", thinBlockers));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourcesBinarySP",
                                                     "VoxelGI/screen_probe_sources_binary.comp.spv", binaryBlockers));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSourcesCoarseBinarySP",
                                                     "VoxelGI/screen_probe_sources_coarse_binary.comp.spv", binaryBlockers));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherSourcesSP",
                                                     "VoxelGI/screen_probe_gather_sources.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistorySourcesSP",
                                                     "VoxelGI/screen_probe_gather_history_sources.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistorySourcesRoughSP",
                                                     "VoxelGI/screen_probe_gather_history_sources_rough.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherHistorySourcesTilesSP",
                                                     "VoxelGI/screen_probe_gather_history_sources_tiles.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeGatherDiffuseSourcesSP",
                                                     "VoxelGI/screen_probe_gather_diffuse_sources.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeHistorySourcesSP",
                                                     "VoxelGI/screen_probe_history_sources.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ScreenProbeSkySourcesSP", "VoxelGI/screen_probe_sky_sources.comp.spv"));
        for (uint32_t bits : {32u, 64u})
        {
            if (bits == 32u || pRenderDevice->GetGPUInfo().supportBufferInt64Atomics)
            {
                const HeapVector<ShaderProgram::StageFile> worldModules = {
                    {RHIShaderStage::eRayGeneration, "VoxelGI/world_cache_trace.rgen.spv"},
                    {RHIShaderStage::eMiss, "VoxelGI/ray_radiance.rmiss.spv"},
                    {RHIShaderStage::eMiss, "VoxelGI/ray_shadow.rmiss.spv"},
                    {RHIShaderStage::eClosestHit, fmt::format("VoxelGI/world_cache_hit_record{}.rchit.spv", bits)},
                    {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha_radiance.rahit.spv"},
                    {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha.rahit.spv"}};
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("WorldCacheTraceHits{}SP", bits)), worldModules));
                HeapVector<ShaderProgram::StageFile> screenModules = worldModules;
                screenModules[0].path                              = "VoxelGI/screen_probe_trace_hits.rgen.spv";
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("ScreenProbeTraceHits{}SP", bits)), screenModules));
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeShadeHits{}SP", bits)),
                                            fmt::format("VoxelGI/screen_probe_shade_hits_fast{}.comp.spv", bits).c_str()));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("ScreenProbeShadeHitsBinary{}SP", bits)),
                    fmt::format("VoxelGI/screen_probe_shade_hits_fast{}.comp.spv", bits), binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("ScreenProbeShadeHitsThin{}SP", bits)),
                    fmt::format("VoxelGI/screen_probe_shade_hits_fast{}.comp.spv", bits), thinBlockers));
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeShadeMiss{}SP", bits)),
                                            fmt::format("VoxelGI/screen_probe_shade_hits{}.comp.spv", bits).c_str()));
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeShadeMissBinary{}SP", bits)),
                                            fmt::format("VoxelGI/screen_probe_shade_hits{}.comp.spv", bits), binaryBlockers));
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("ScreenProbeShadeMissThin{}SP", bits)),
                                            fmt::format("VoxelGI/screen_probe_shade_hits{}.comp.spv", bits), thinBlockers));
                screenModules[0].path = "VoxelGI/glossy_reflection_trace_hits.rgen.spv";
                manager.StoreProgram(
                    ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyTraceHits{}SP", bits)), screenModules));
                screenModules[0].path = "VoxelGI/glossy_reflection_trace.rgen.spv";
                screenModules[3].path = fmt::format("VoxelGI/glossy_reflection_hit{}.rchit.spv", bits);
                manager.StoreProgram(
                    ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyTrace{}SP", bits)), screenModules));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyTraceBinary{}SP", bits)), screenModules, true, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyTraceThin{}SP", bits)),
                                                                screenModules, true, thinBlockers));
                screenModules[0].path = "VoxelGI/glossy_reflection_uncovered.rgen.spv";
                manager.StoreProgram(
                    ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyUncovered{}SP", bits)), screenModules));
                manager.StoreProgram(ZEN_NEW()
                                         RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyUncoveredBinary{}SP", bits)),
                                                          screenModules, true, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyUncoveredThin{}SP", bits)), screenModules, true, thinBlockers));
                screenModules[0].path = "VoxelGI/glossy_reflection_uncovered_simple.rgen.spv";
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyUncoveredSimple{}SP", bits)), screenModules));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(pRenderDevice,
                                                                NameID(fmt::format("GlossyUncoveredSimpleBinary{}SP", bits)),
                                                                screenModules, true, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(pRenderDevice,
                                                                NameID(fmt::format("GlossyUncoveredSimpleThin{}SP", bits)),
                                                                screenModules, true, thinBlockers));
                screenModules[0].path = "VoxelGI/glossy_reflection_edge_shade.rgen.spv";
                manager.StoreProgram(
                    ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyEdgeShade{}SP", bits)), screenModules));
                manager.StoreProgram(ZEN_NEW()
                                         RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyEdgeShadeBinary{}SP", bits)),
                                                          screenModules, true, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeShadeThin{}SP", bits)), screenModules, true, thinBlockers));
                screenModules[0].path = "VoxelGI/glossy_reflection_bounce.rgen.spv";
                manager.StoreProgram(
                    ZEN_NEW() RayTracingFileSP(pRenderDevice, NameID(fmt::format("GlossyBounce{}SP", bits)), screenModules));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyBounceBinary{}SP", bits)), screenModules, true, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyBounceThin{}SP", bits)), screenModules, true, thinBlockers));
                for (bool noGuide : {false, true})
                {
                    for (bool restir : {false, true})
                    {
                        for (bool young : {false, true})
                        {
                            HeapVector<ShaderProgram::StageFile> worldTraceModules = worldModules;
                            worldTraceModules[0] = {RHIShaderStage::eRayGeneration,
                                                    fmt::format("VoxelGI/hybrid_trace{}{}{}.rgen.spv", restir ? "_restir" : "",
                                                                noGuide ? "_noguide" : "", young ? "_young" : "")};
                            worldTraceModules[3] = {RHIShaderStage::eClosestHit,
                                                    fmt::format("VoxelGI/world_cache_pixel_hit{}.rchit.spv", bits)};
                            StoreRayGuidePrograms(manager, pRenderDevice,
                                                  fmt::format("WorldCacheTrace{}{}{}{}SP", restir ? "ReSTIR" : "",
                                                              noGuide ? "NoGuide" : "", young ? "Young" : "", bits),
                                                  worldTraceModules, !noGuide);
                        }
                    }
                }
            }
        }
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridGuidePrepareSP", "VoxelGI/hybrid_guide_prepare.comp.spv");
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridGuidePrepareCountsSP",
                                "VoxelGI/hybrid_guide_prepare_counts.comp.spv");
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridGuideFinishSP", "VoxelGI/hybrid_guide_finish.comp.spv");
        for (bool restir : {false, true})
        {
            for (bool noGuide : {false, true})
            {
                HeapVector<ShaderProgram::StageFile> modules = {
                    {RHIShaderStage::eRayGeneration,
                     noGuide
                         ? (restir ? "VoxelGI/hybrid_trace_restir_noguide.rgen.spv" : "VoxelGI/hybrid_trace_noguide.rgen.spv")
                         : (restir ? "VoxelGI/hybrid_trace_restir.rgen.spv" : "VoxelGI/hybrid_trace.rgen.spv")},
                    {RHIShaderStage::eMiss, "VoxelGI/ray_radiance.rmiss.spv"},
                    {RHIShaderStage::eMiss, "VoxelGI/ray_shadow.rmiss.spv"},
                    {RHIShaderStage::eClosestHit,
                     noGuide ? "VoxelGI/hybrid_hit_noguide.rchit.spv" : "VoxelGI/hybrid_hit.rchit.spv"},
                    {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha_radiance.rahit.spv"},
                    {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha.rahit.spv"}};
                const char* name = noGuide ? (restir ? "HybridTraceReSTIRNoGuidePipelineSP" : "HybridTraceNoGuidePipelineSP")
                                           : (restir ? "HybridTraceReSTIRPipelineSP" : "HybridTracePipelineSP");
                for (bool young : {false, true})
                {
                    std::string traceName(name);
                    if (young)
                    {
                        traceName.insert(traceName.size() - 2u, "Young");
                        modules[0].path.insert(modules[0].path.find(".rgen"), "_young");
                    }
                    StoreRayGuidePrograms(manager, pRenderDevice, traceName, modules, !noGuide);
                }
            }
        }
        const HeapVector<ShaderProgram::StageFile> countModules = {
            {RHIShaderStage::eRayGeneration, "VoxelGI/hybrid_trace_counts.rgen.spv"},
            {RHIShaderStage::eMiss, "VoxelGI/ray_radiance_counts.rmiss.spv"},
            {RHIShaderStage::eMiss, "VoxelGI/ray_shadow.rmiss.spv"},
            {RHIShaderStage::eClosestHit, "VoxelGI/hybrid_hit_counts.rchit.spv"},
            {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha_radiance_counts.rahit.spv"},
            {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha_shadow_counts.rahit.spv"}};
        StoreRayGuidePrograms(manager, pRenderDevice, "HybridTracePipelineCountsSP", countModules, true);
        // Visibility-only programs: their rays use the shadow rays' miss and alpha-tested any-hit.
        const char* const shadowRayPrograms[][2] = {
            {"ReSTIRTemporalPipelineSP", "VoxelGI/restir_temporal.rgen.spv"},
            {"ReSTIRSpatialDiffusePipelineSP", "VoxelGI/restir_spatial_diffuse.rgen.spv"},
            {"ReSTIRSpatialReflectionPipelineSP", "VoxelGI/restir_spatial_reflection.rgen.spv"}};
        for (const char* const(&program)[2] : shadowRayPrograms)
        {
            const HeapVector<ShaderProgram::StageFile> modules = {{RHIShaderStage::eRayGeneration, program[1]},
                                                                  {RHIShaderStage::eMiss, "VoxelGI/ray_shadow.rmiss.spv"},
                                                                  {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha.rahit.spv"}};
            manager.StoreProgram(ZEN_NEW() RayTracingFileSP(pRenderDevice, program[0], modules));
        }
        for (bool counts : {false, true})
        {
            const HeapVector<ShaderProgram::StageFile> occluders = {
                {RHIShaderStage::eRayGeneration,
                 counts ? "ShadowMapping/light_occluders_counts.rgen.spv" : "ShadowMapping/light_occluders.rgen.spv"},
                {RHIShaderStage::eMiss, "VoxelGI/ray_triangle.rmiss.spv"},
                {RHIShaderStage::eClosestHit, "VoxelGI/ray_triangle.rchit.spv"},
                {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha_triangle.rahit.spv"}};
            manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                pRenderDevice, counts ? "LightOccludersPipelineCountsSP" : "LightOccludersPipelineSP", occluders));
            if (!counts)
            {
                HeapVector<ShaderProgram::StageFile> blockers = occluders;
                blockers[0].path                              = "ShadowMapping/receiver_visibility_coarse.rgen.spv";
                manager.StoreProgram(ZEN_NEW() RayTracingFileSP(pRenderDevice, "ReceiverVisibilityCoarseSP", blockers));
            }
        }
        // Receiver visibility uses compute except when recording ray counts.
        for (bool wide : {false, true})
        {
            const HeapVector<ShaderProgram::StageFile> modules = {
                {RHIShaderStage::eRayGeneration, wide ? "ShadowMapping/receiver_visibility_wide_counts.rgen.spv"
                                                      : "ShadowMapping/receiver_visibility_counts.rgen.spv"},
                {RHIShaderStage::eMiss, "VoxelGI/ray_shadow.rmiss.spv"},
                {RHIShaderStage::eAnyHit, "VoxelGI/ray_alpha.rahit.spv"}};
            manager.StoreProgram(ZEN_NEW() RayTracingFileSP(
                pRenderDevice, wide ? "ReceiverVisibilityWideCountsSP" : "ReceiverVisibilityCountsSP", modules));
        }
        manager.StoreProgram(ZEN_NEW()
                                 HybridGraphicsSP(pRenderDevice, "DeferredPipelineShadowsSP", "SceneRenderer/deferred.vert.spv",
                                                  "SceneRenderer/hybrid_gi_visibility_read.frag.spv"));
        manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredPipelineShadowsBinarySP",
                                                        "SceneRenderer/deferred.vert.spv",
                                                        "SceneRenderer/hybrid_gi_visibility_read.frag.spv", binaryBlockers));
        manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredPipelineShadowsThinSP",
                                                        "SceneRenderer/deferred.vert.spv",
                                                        "SceneRenderer/hybrid_gi_visibility_read.frag.spv", thinBlockers));
        if (pRenderDevice->GetGPUInfo().supportFragmentStoresAndAtomics)
        {
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredPipelineShadowsCaptureSP",
                                                            "SceneRenderer/deferred.vert.spv",
                                                            "SceneRenderer/hybrid_gi_visibility_read_capture.frag.spv"));
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(
                pRenderDevice, "DeferredPipelineShadowsCaptureBinarySP", "SceneRenderer/deferred.vert.spv",
                "SceneRenderer/hybrid_gi_visibility_read_capture.frag.spv", binaryBlockers));
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(
                pRenderDevice, "DeferredPipelineShadowsCaptureThinSP", "SceneRenderer/deferred.vert.spv",
                "SceneRenderer/hybrid_gi_visibility_read_capture.frag.spv", thinBlockers));
        }
    }
    if (pRenderDevice->GetGPUInfo().rayQuery.IsUsable())
    {
        // Ray-query programs, which only hardware providers select.
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "LightOccludersCountsSP", "ShadowMapping/light_occluders_counts.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "LightOccludersSP", "ShadowMapping/light_occluders.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ReceiverVisibilityCoarseComputeSP",
                                                     "ShadowMapping/receiver_visibility_coarse.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "GlossyEdgeCoverageSP", "VoxelGI/glossy_reflection_edge_coverage.comp.spv"));
        const HashMap<uint32_t, RHIShaderSpecializationValue> opaqueShadowBlockers{{8u, false}, {9u, false}, {10u, true}};
        for (bool refine : {false, true})
        {
            for (bool wide : {false, true})
            {
                const std::string file =
                    fmt::format("ShadowMapping/receiver_visibility{}{}.comp.spv", refine ? "_refine" : "", wide ? "_wide" : "");
                const std::string base =
                    fmt::format("ReceiverVisibilityCompute{}{}", refine ? "Refine" : "", wide ? "Wide" : "");
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(base + "SP"), file));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(base + "ThinSP"), file, thinBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(base + "BinarySP"), file, binaryBlockers));
                manager.StoreProgram(ZEN_NEW()
                                         ComputeFileSP(pRenderDevice, NameID(base + "OpaqueSP"), file, opaqueShadowBlockers));
            }
        }
        for (uint32_t bits : {32u, 64u})
        {
            if (bits == 32u || pRenderDevice->GetGPUInfo().supportBufferInt64Atomics)
            {
                const std::string traceFile = fmt::format("VoxelGI/glossy_reflection_trace_query{}.comp.spv", bits);
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GlossyTraceQuery{}SP", bits)), traceFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyTraceQueryBinary{}SP", bits)), traceFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyTraceQueryThin{}SP", bits)), traceFile, thinBlockers));
                const std::string shadeFile = fmt::format("VoxelGI/glossy_reflection_shade_hits{}.comp.spv", bits);
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GlossyShadeHits{}SP", bits)), shadeFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyShadeHitsBinary{}SP", bits)), shadeFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyShadeHitsThin{}SP", bits)), shadeFile, thinBlockers));
                const std::string bounceFile = fmt::format("VoxelGI/glossy_reflection_bounce_query{}.comp.spv", bits);
                manager.StoreProgram(
                    ZEN_NEW() ComputeFileSP(pRenderDevice, NameID(fmt::format("GlossyBounceQuery{}SP", bits)), bounceFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyBounceQueryBinary{}SP", bits)), bounceFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyBounceQueryThin{}SP", bits)), bounceFile, thinBlockers));
                const std::string edgeShadeFile = fmt::format("VoxelGI/glossy_reflection_edge_shade_hits{}.comp.spv", bits);
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeShadeHits{}SP", bits)), edgeShadeFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeShadeHitsBinary{}SP", bits)), edgeShadeFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeShadeHitsThin{}SP", bits)), edgeShadeFile, thinBlockers));
                const std::string edgeBounceFile = fmt::format("VoxelGI/glossy_reflection_edge_bounce_query{}.comp.spv", bits);
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeBounceQuery{}SP", bits)), edgeBounceFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice,
                                                             NameID(fmt::format("GlossyEdgeBounceQueryBinary{}SP", bits)),
                                                             edgeBounceFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyEdgeBounceQueryThin{}SP", bits)), edgeBounceFile, thinBlockers));
                const std::string uncoveredFile = fmt::format("VoxelGI/glossy_reflection_uncovered_query{}.comp.spv", bits);
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyUncoveredQuery{}SP", bits)), uncoveredFile));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyUncoveredQueryBinary{}SP", bits)), uncoveredFile, binaryBlockers));
                manager.StoreProgram(ZEN_NEW() ComputeFileSP(
                    pRenderDevice, NameID(fmt::format("GlossyUncoveredQueryThin{}SP", bits)), uncoveredFile, thinBlockers));
            }
        }
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceHardwareYoungSP",
                                "VoxelGI/hybrid_trace_hardware_young.comp.spv");
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceHardwareNoGuideYoungSP",
                                                     "VoxelGI/hybrid_trace_hardware_noguide_young.comp.spv"));
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceReSTIRHardwareYoungSP",
                                "VoxelGI/hybrid_trace_restir_hardware_young.comp.spv");
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceReSTIRHardwareNoGuideYoungSP",
                                                     "VoxelGI/hybrid_trace_restir_hardware_noguide_young.comp.spv"));
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceHardwareSP", "VoxelGI/hybrid_trace_hardware.comp.spv");
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceReSTIRHardwareSP",
                                "VoxelGI/hybrid_trace_restir_hardware.comp.spv");
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceHardwareNoGuideSP",
                                                     "VoxelGI/hybrid_trace_hardware_noguide.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTraceReSTIRHardwareNoGuideSP",
                                                     "VoxelGI/hybrid_trace_restir_hardware_noguide.comp.spv"));
        manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "ReSTIRTemporalSP", "VoxelGI/restir_temporal.comp.spv"));
        // Spatial reuse runs one signal per dispatch; see restir_reuse.glsl.
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ReSTIRSpatialDiffuseSP", "VoxelGI/restir_spatial_diffuse.comp.spv"));
        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ReSTIRSpatialReflectionSP", "VoxelGI/restir_spatial_reflection.comp.spv"));
        manager.StoreProgram(ZEN_NEW()
                                 ComputeFileSP(pRenderDevice, "ReSTIRLobeIntegralSP", "VoxelGI/restir_lobe_integral.comp.spv"));
        StoreGuideTracePrograms(manager, pRenderDevice, "HybridTraceHardwareCountsSP",
                                "VoxelGI/hybrid_trace_hardware_counts.comp.spv");
        manager.StoreProgram(ZEN_NEW()
                                 HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsSP", "SceneRenderer/deferred.vert.spv",
                                                  "SceneRenderer/hybrid_gi_shadows.frag.spv"));
        // Visibility variants also export each receiver's shadow-ray results for resting decals.
        manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsVisibilitySP",
                                                        "SceneRenderer/deferred.vert.spv",
                                                        "SceneRenderer/hybrid_gi_shadows_visibility.frag.spv"));
        StoreForwardRayShadowPrograms(manager, pRenderDevice, "ForwardHardwareShadowsSP",
                                      "SceneRenderer/forward_material_shadows.frag.spv");
        manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "ForwardScatterHardwareShadowsSP",
                                                        "SceneRenderer/offscreen.vert.spv",
                                                        "SceneRenderer/forward_scatter_shadows.frag.spv"));
        if (pRenderDevice->GetGPUInfo().supportFragmentStoresAndAtomics)
        {
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsCaptureSP",
                                                            "SceneRenderer/deferred.vert.spv",
                                                            "SceneRenderer/hybrid_gi_shadows_capture.frag.spv"));
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsCaptureVisibilitySP",
                                                            "SceneRenderer/deferred.vert.spv",
                                                            "SceneRenderer/hybrid_gi_shadows_capture_visibility.frag.spv"));
            StoreForwardRayShadowPrograms(manager, pRenderDevice, "ForwardHardwareShadowsCaptureSP",
                                          "SceneRenderer/forward_material_shadows_capture.frag.spv");
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsCountsSP",
                                                            "SceneRenderer/deferred.vert.spv",
                                                            "SceneRenderer/hybrid_gi_shadows_counts.frag.spv"));
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredHardwareShadowsCountsVisibilitySP",
                                                            "SceneRenderer/deferred.vert.spv",
                                                            "SceneRenderer/hybrid_gi_shadows_counts_visibility.frag.spv"));
            StoreForwardRayShadowPrograms(manager, pRenderDevice, "ForwardHardwareShadowsCountsSP",
                                          "SceneRenderer/forward_material_shadows_counts.frag.spv");
            manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "ForwardScatterHardwareShadowsCountsSP",
                                                            "SceneRenderer/offscreen.vert.spv",
                                                            "SceneRenderer/forward_scatter_shadows_counts.frag.spv"));
        }
    }
    // Reference diagnostic mean; every other GI frame uses the GIDenoise passes.
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "HybridTemporalReferenceSP", "VoxelGI/hybrid_temporal_reference.comp.spv"));

    if (pRenderDevice->GetGPUInfo().supportFragmentStoresAndAtomics)
    {
        manager.StoreProgram(ZEN_NEW()
                                 HybridGraphicsSP(pRenderDevice, "DeferredLightingCaptureSP", "SceneRenderer/deferred.vert.spv",
                                                  "SceneRenderer/deferred_capture.frag.spv"));

        StoreForwardMaterialPrograms(manager, pRenderDevice, "ForwardHybridGICaptureSP",
                                     "SceneRenderer/forward_material_hybrid_capture.frag.spv");
        manager.StoreProgram(ZEN_NEW()
                                 HybridGraphicsSP(pRenderDevice, "DeferredHybridGICaptureSP", "SceneRenderer/deferred.vert.spv",
                                                  "SceneRenderer/hybrid_gi_capture.frag.spv"));

        manager.StoreProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "ClearLightingCaptureSP", "SceneRenderer/clear_lighting_capture.comp.spv"));
    }

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelClearOwnersAveragedSP",
                                                 "VoxelGI/clear_owners_averaged.comp.spv", volumeConstants));

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelResolveAlbedoAveragedSP",
                                                 "VoxelGI/resolve_albedo_averaged.comp.spv", volumeConstants));

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelResolveSurfaceAveragedSP",
                                                 "VoxelGI/resolve_surface_averaged.comp.spv", volumeConstants));

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelInjectRadianceAveragedSP",
                                                 "VoxelGI/inject_radiance_averaged.comp.spv", volumeConstants));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelizationCompAveragedSP", "VoxelGI/voxelization_averaged.comp.spv"));

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "LightMarkerSP", "SceneRenderer/light_marker.vert.spv",
                                                    "SceneRenderer/light_marker.frag.spv"));

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "LightBallSP", "SceneRenderer/light_ball.vert.spv",
                                                    "SceneRenderer/light_ball.frag.spv"));

    StoreForwardMaterialPrograms(manager, pRenderDevice, "ForwardMaterialSP", "SceneRenderer/forward_material.frag.spv");

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "ForwardBackgroundSP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/forward_background.frag.spv"));

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "ForwardToneMapSP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/forward_tonemap.frag.spv"));

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "ForwardScatterSP", "SceneRenderer/offscreen.vert.spv",
                                                    "SceneRenderer/forward_scatter.frag.spv"));

    manager.StoreProgram(ZEN_NEW()
                             HybridGraphicsSP(pRenderDevice, "ForwardScatterVoxelGISP", "SceneRenderer/offscreen.vert.spv",
                                              "SceneRenderer/forward_scatter_voxel.frag.spv"));

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "SceneShadowSP", "ShadowMapping/scene_shadow.vert.spv",
                                                    "ShadowMapping/scene_shadow.frag.spv"));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "SceneShadowMaxDepthSP", "ShadowMapping/scene_shadow_max_depth.comp.spv"));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelFilterAlbedoSP", "VoxelGI/filter_albedo.comp.spv", volumeConstants));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelFilterRadianceSP", "VoxelGI/filter_radiance.comp.spv", volumeConstants));

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelInjectMeshRadianceSP",
                                                 "VoxelGI/inject_mesh_radiance.comp.spv", volumeConstants));

    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelInjectMeshRadianceAveragedSP",
                                                 "VoxelGI/inject_mesh_radiance_averaged.comp.spv", volumeConstants));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelClearOwnersSP", "VoxelGI/clear_owners.comp.spv", volumeConstants));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelResolveAlbedoSP", "VoxelGI/resolve_albedo.comp.spv", volumeConstants));

    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelResolveSurfaceSP", "VoxelGI/resolve_surface.comp.spv", volumeConstants));

    StoreMaterialUVPrograms(manager, pRenderDevice, "GBufferSP", "SceneRenderer/offscreen.vert.spv",
                            "SceneRenderer/offscreen.frag.spv");
    StoreMaterialUVPrograms(manager, pRenderDevice, "GBufferMaskedSP", "SceneRenderer/offscreen.vert.spv",
                            "SceneRenderer/offscreen_masked.frag.spv");
    if (SupportsGBufferCulling(pRenderDevice->GetGPUInfo()))
    {
        StoreMaterialUVPrograms(manager, pRenderDevice, "GBufferIndirectSP", "SceneRenderer/offscreen_indirect.vert.spv",
                                "SceneRenderer/offscreen_indirect.frag.spv");
        StoreMaterialUVPrograms(manager, pRenderDevice, "GBufferMaskedIndirectSP", "SceneRenderer/offscreen_indirect.vert.spv",
                                "SceneRenderer/offscreen_masked_indirect.frag.spv");
        manager.StoreWarmedComputeProgram(
            ZEN_NEW() ComputeFileSP(pRenderDevice, "SceneFrustumCullSP", "SceneRenderer/frustum_cull.comp.spv"));
    }

    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredLightingSP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/deferred.frag.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "DeferredShadowMapsSP", "SceneRenderer/deferred.vert.spv",
                                                    "SceneRenderer/deferred_shadows.frag.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "EnvMapIrradianceSP", "Environment/filtercube.vert.spv",
                                                    "Environment/irradiancecube.frag.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "EnvMapPrefilteredSP", "Environment/filtercube.vert.spv",
                                                    "Environment/prefilterenvmap.frag.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "SkyboxRenderSP", "SceneRenderer/deferred.vert.spv",
                                                    "Environment/skybox.frag.spv"));
    manager.StoreProgram(ZEN_NEW() HybridGraphicsSP(pRenderDevice, "EnvMapBRDFLutGenSP", "Environment/genbrdflut.vert.spv",
                                                    "Environment/genbrdflut.frag.spv"));
    manager.StoreProgram(
        ZEN_NEW() HybridGraphicsSP(pRenderDevice, "VoxelDrawSP2", "VoxelGI/voxel_vis.vert.spv", "VoxelGI/voxel_vis.frag.spv"));

    manager.StoreProgram(ZEN_NEW()
                             ComputeFileSP(pRenderDevice, "ResetComputeIndirectSP", "VoxelGI/reset_compute_indirect.comp.spv"));
    manager.StoreProgram(ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelizationCompSP", "VoxelGI/voxelization.comp.spv"));
    manager.StoreProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelInjectRadianceSP", "VoxelGI/inject_radiance.comp.spv", volumeConstants));

    // Warm programs first used when selecting a voxel debug view.
    manager.StoreWarmedComputeProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "ResetDrawIndirectSP", "VoxelGI/reset_draw_indirect.comp.spv"));
    manager.StoreWarmedComputeProgram(
        ZEN_NEW() ComputeFileSP(pRenderDevice, "VoxelPreDrawSP", "VoxelGI/voxel_pre_draw.comp.spv", volumeConstants));
}
} // namespace

void ConfigureShaderVariants(RenderDevice& device, bool hybridHitStream)
{
    device.GetShaderProgramManager().SetVariantSelector(StockShaderVariants{device, hybridHitStream});
}

bool UsesHybridHitStream(const RenderDevice& device)
{
    const StockShaderVariants* variants = device.GetShaderProgramManager().GetVariantSelector().target<StockShaderVariants>();
    return variants && variants->hybridHitStream;
}

bool BuildShaderPrograms(RenderDevice& device, bool hybridHitStream)
{
    ShaderProgramManager&                 manager  = device.GetShaderProgramManager();
    ShaderProgramManager::VariantSelector previous = manager.GetVariantSelector();
    ConfigureShaderVariants(device, hybridHitStream);
    const bool valid = manager.BuildPrograms(RegisterBuiltInPrograms);
    if (!valid)
    {
        // The previous programs remain live. Their buffer layouts must remain in force too.
        manager.SetVariantSelector(std::move(previous));
    }
    return valid;
}
} // namespace zen::rc
