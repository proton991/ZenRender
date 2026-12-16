#include "ZenRender/Features/GI/VoxelGISettings.h"
#include <algorithm>

namespace zen::rc
{
namespace
{
constexpr GIMethod   kOptimalMethod   = GIMethod::ScreenProbes;
constexpr GIDenoiser kOptimalDenoiser = GIDenoiser::Spatiotemporal;
constexpr GIShadows  kOptimalShadows  = GIShadows::RayTracedReuse;

const char* const kMethodNames[]      = {"per-pixel",     "per-pixel-restir", "per-pixel-cache", "per-pixel-restir-cache",
                                         "screen-probes", "pixel-gather"};
const char* const kTracingNames[]     = {"auto", "compute", "ray-queries", "rt-pipeline"};
const char* const kDenoiserNames[]    = {"spatiotemporal", "temporal", "spatial", "off"};
const char* const kShadowNames[]      = {"maps", "ray-traced", "ray-traced-reuse"};
const char* const kPresetNames[]      = {"custom", "optimal"};

// The optimal configuration for hardware RT with an automatic provider; content is kept.
void ApplyOptimalDefaults(VoxelGIRuntimeSettings& settings)
{
    VoxelGIRuntimeSettings optimal;
    CopyVoxelGIContent(settings, optimal);
    optimal.cone.worldCacheBudgetMiB        = settings.cone.worldCacheBudgetMiB;
    optimal.cone.samplingPhase              = settings.cone.samplingPhase;
    optimal.cone.anchoredProbeHistoryFrames = settings.cone.anchoredProbeHistoryFrames;
    optimal.cone.fastProbeGather            = settings.cone.fastProbeGather;
    optimal.cone.sampleLocalLights          = settings.cone.sampleLocalLights;
    optimal.optimal                         = true;
    optimal.resolution                      = 128;
    SetGITracing(optimal.cone, GITracing::Automatic);
    SetGIMethod(optimal.cone, kOptimalMethod);
    SetGIDenoiser(optimal.cone, kOptimalDenoiser);
    SetGIShadows(optimal.cone, kOptimalShadows);
    settings = optimal;
}
} // namespace

void CopyVoxelGIContent(const VoxelGIRuntimeSettings& source, VoxelGIRuntimeSettings& target)
{
    target.cone.indirectDiffuse     = source.cone.indirectDiffuse;
    target.cone.indirectIntensity   = source.cone.indirectIntensity;
    target.cone.analyticLighting    = source.cone.analyticLighting;
    target.cone.environmentLighting = source.cone.environmentLighting;
    target.cone.emissiveLighting    = source.cone.emissiveLighting;
    target.cone.specularOcclusion   = source.cone.specularOcclusion;
    target.cone.reflections         = source.cone.reflections;
    target.cone.shadows             = source.cone.shadows;
    target.asyncCompute             = source.asyncCompute;
    target.averagedReflectance      = source.averagedReflectance;
    target.reflectanceBudgetBytes   = source.reflectanceBudgetBytes;
}

GIMethod GetGIMethod(const VoxelGISettings& settings)
{
    GIMethod method = settings.restirGI ? GIMethod::PixelReSTIR : GIMethod::Pixel;
    if (settings.pixelGather)
    {
        method = GIMethod::PixelGather;
    }
    else if (settings.screenProbeGI)
    {
        method = GIMethod::ScreenProbes;
    }
    else if (settings.worldRadianceCache)
    {
        method = settings.restirGI ? GIMethod::PixelReSTIRCache : GIMethod::PixelCache;
    }
    return method;
}

bool IsGIMethodOffered(GIMethod method)
{
    return method == GIMethod::ScreenProbes || method == GIMethod::PixelGather;
}

const char* GetGIMethodName(GIMethod method)
{
    return kMethodNames[std::min(static_cast<uint32_t>(method), static_cast<uint32_t>(GIMethod::Count) - 1)];
}

GITracing GetGITracing(const VoxelGISettings& settings)
{
    GITracing tracing = GITracing::Automatic;
    if (settings.rayProvider == VoxelGISettings::RayProvider::Voxel)
    {
        tracing = GITracing::Compute;
    }
    else if (settings.rayProvider == VoxelGISettings::RayProvider::Hardware)
    {
        tracing = settings.rayTracingPipeline ? GITracing::RayTracingPipeline : GITracing::RayQueries;
    }
    return tracing;
}

void SetGITracing(VoxelGISettings& settings, GITracing tracing)
{
    using Provider              = VoxelGISettings::RayProvider;
    settings.rayProvider        = tracing == GITracing::Automatic ? Provider::Auto
                                : tracing == GITracing::Compute   ? Provider::Voxel
                                                                  : Provider::Hardware;
    settings.rayTracingPipeline = tracing != GITracing::RayQueries;
    if (settings.pixelGather)
    {
        // A tracing override explicitly supplied after selecting the method also governs fallback.
        settings.pixelGatherFallback.rayProvider        = settings.rayProvider;
        settings.pixelGatherFallback.rayTracingPipeline = settings.rayTracingPipeline;
    }
}

bool IsGITracingOffered(GITracing tracing)
{
    return tracing != GITracing::RayQueries && tracing < GITracing::Count;
}

const char* GetGITracingName(GITracing tracing)
{
    return kTracingNames[std::min(static_cast<uint32_t>(tracing), static_cast<uint32_t>(GITracing::Count) - 1)];
}

GIDenoiser GetGIDenoiser(const VoxelGISettings& settings)
{
    return settings.temporal ? (settings.filter ? GIDenoiser::Spatiotemporal : GIDenoiser::Temporal)
                             : (settings.filter ? GIDenoiser::Spatial : GIDenoiser::Off);
}

void SetGIDenoiser(VoxelGISettings& settings, GIDenoiser denoiser)
{
    settings.temporal = denoiser == GIDenoiser::Spatiotemporal || denoiser == GIDenoiser::Temporal;
    settings.filter   = denoiser == GIDenoiser::Spatiotemporal || denoiser == GIDenoiser::Spatial;
}

const char* GetGIDenoiserName(GIDenoiser denoiser)
{
    return kDenoiserNames[std::min(static_cast<uint32_t>(denoiser), static_cast<uint32_t>(GIDenoiser::Count) - 1)];
}

GIShadows GetGIShadows(const VoxelGISettings& settings)
{
    return !settings.rtShadows        ? GIShadows::ShadowMaps
         : settings.UsesShadowReuse() ? GIShadows::RayTracedReuse
                                      : GIShadows::RayTraced;
}

void SetGIShadows(VoxelGISettings& settings, GIShadows shadows)
{
    settings.rtShadows         = shadows != GIShadows::ShadowMaps;
    settings.nativeShadowReuse = shadows == GIShadows::RayTracedReuse;
    settings.shadowReuse       = settings.nativeShadowReuse;
}

const char* GetGIShadowsName(GIShadows shadows)
{
    return kShadowNames[std::min(static_cast<uint32_t>(shadows), static_cast<uint32_t>(GIShadows::Count) - 1)];
}

const char* GetGIMethodUnavailableReason(GIMethod method, GITracing tracing)
{
    const bool restir =
        method == GIMethod::PixelReSTIR || method == GIMethod::PixelReSTIRCache || method == GIMethod::PixelGather;
    const bool  cache  = method == GIMethod::PixelCache || method == GIMethod::PixelReSTIRCache
                      || method == GIMethod::ScreenProbes || method == GIMethod::PixelGather;
    const char* reason = nullptr;
    if (restir && tracing == GITracing::Compute)
    {
        reason = "ReSTIR reuse needs hardware RT";
    }
    else if (cache && tracing == GITracing::RayQueries)
    {
        reason = "The world cache needs the RT pipeline or Compute";
    }
    return reason;
}

const char* GetGITracingUnavailableReason(GITracing tracing, const RHIGPUInfo& gpu)
{
    const char* reason = nullptr;
    if (tracing == GITracing::RayQueries || tracing == GITracing::RayTracingPipeline)
    {
        VoxelGISettings settings;
        SetGITracing(settings, tracing);
        reason = GetHardwareTierUnavailableReason(settings, gpu);
    }
    return reason;
}

void ApplyOptimalVoxelGIConfiguration(VoxelGIRuntimeSettings& settings, const RHIGPUInfo& gpu)
{
    // An explicitly forced provider stays; the rest follows its tier.
    const VoxelGISettings::RayProvider provider = settings.cone.rayProvider;
    ApplyOptimalDefaults(settings);
    settings.cone.rayProvider = provider;
    // Automatic falls back to field tracing for the same gather. A hardware-only request
    // on a query-only device uses the per-pixel method supported by that tier.
    if (provider == VoxelGISettings::RayProvider::Hardware && gpu.rayQuery.IsUsable()
        && GetGITracingUnavailableReason(GITracing::RayTracingPipeline, gpu) != nullptr)
    {
        SetGITracing(settings.cone, GITracing::RayQueries);
        SetGIMethod(settings.cone, GetOptimalGIMethod(GITracing::RayQueries));
        settings.cone.pixelResolutionDivisor = 0;
    }
}

bool IsOptimalVoxelGIConfiguration(const VoxelGIRuntimeSettings& settings)
{
    VoxelGIRuntimeSettings optimal = settings;
    ApplyOptimalDefaults(optimal);
    optimal.cone.rayProvider = settings.cone.rayProvider;
    return settings.optimal && optimal == settings;
}

GITracing GetOptimalGITracing(bool rayQueries, bool rayTracingPipeline)
{
    return rayQueries && rayTracingPipeline ? GITracing::RayTracingPipeline : GITracing::Compute;
}

GIMethod GetOptimalGIMethod(GITracing tracing)
{
    return tracing == GITracing::RayQueries ? GIMethod::PixelReSTIR : kOptimalMethod;
}

const char* GetVoxelGIPresetName(VoxelGIPreset preset)
{
    return kPresetNames[preset <= VoxelGIPreset::Optimal ? static_cast<uint32_t>(preset) : 0];
}

bool ApplyVoxelGIPreset(VoxelGIPreset preset, VoxelGIRuntimeSettings& settings)
{
    const bool valid = preset == VoxelGIPreset::Optimal;
    if (valid)
    {
        ApplyOptimalDefaults(settings);
    }
    return valid;
}

VoxelGIPreset GetVoxelGIPreset(const VoxelGIRuntimeSettings& settings)
{
    return IsOptimalVoxelGIConfiguration(settings) ? VoxelGIPreset::Optimal : VoxelGIPreset::Custom;
}

const char* ResolveVoxelGIAutomaticProvider(VoxelGIRuntimeSettings& settings, const RHIGPUInfo& gpu)
{
    const char* reason = "explicit_provider";
    if (IsOptimalVoxelGIConfiguration(settings))
    {
        ApplyOptimalVoxelGIConfiguration(settings, gpu);
    }
    else
    {
        // An edited configuration field wins over the optimal choice.
        settings.optimal = false;
    }
    if (settings.cone.pixelGather
        && (GetGITracingUnavailableReason(GITracing::RayTracingPipeline, gpu) != nullptr
            || settings.cone.rayProvider == VoxelGISettings::RayProvider::Voxel || !settings.cone.rayTracingPipeline))
    {
        const VoxelGISettings::RayProvider provider = settings.cone.rayProvider;
        SetGIMethod(settings.cone, GIMethod::PixelReSTIRCache);
        // A backend override can be applied directly by a launch after the method was selected.
        if (provider != VoxelGISettings::RayProvider::Auto)
        {
            settings.cone.rayProvider = provider;
        }
    }
    if (settings.cone.rayProvider == VoxelGISettings::RayProvider::Auto)
    {
        // Capability decides, never device or driver identity. Usable ray queries imply the
        // acceleration-structure, device-address and build features the hardware tier needs; the
        // RT-pipeline tier also needs its pipelines. A scene that cannot build its structures
        // moves the automatic tier to Compute at runtime (VoxelGIRenderer::SetAutomaticTier).
        const char* unavailable = GetHardwareTierUnavailableReason(settings.cone, gpu);
        settings.cone.rayProvider =
            unavailable == nullptr ? VoxelGISettings::RayProvider::Hardware : VoxelGISettings::RayProvider::Voxel;
        reason = unavailable == nullptr ? "ray_query_available" : unavailable;
    }
    return reason;
}

bool ValidateVoxelGIRuntimeSettings(const VoxelGIRuntimeSettings& settings)
{
    const bool async = settings.asyncCompute == AsyncComputeMode::eDisabled || settings.asyncCompute == AsyncComputeMode::eAuto;

    return (settings.resolution == 64 || settings.resolution == 128 || settings.resolution == 256)
        && ValidateVoxelGISettings(settings.cone)
        && (!settings.cone.pixelGather
            || (settings.cone.restirGI && settings.cone.worldRadianceCache && !settings.cone.screenProbeGI))
        && async && (!settings.averagedReflectance || settings.reflectanceBudgetBytes != 0)
        && settings.shadowMapResolution >= 128 && settings.shadowMapResolution <= 2048;
}

bool RequiresVoxelGIRebuild(const VoxelGIRuntimeSettings& previous, const VoxelGIRuntimeSettings& next)
{
    return previous.averagedReflectance != next.averagedReflectance
        || ((previous.averagedReflectance || next.averagedReflectance)
            && previous.reflectanceBudgetBytes != next.reflectanceBudgetBytes)
        || previous.resolution != next.resolution;
}

} // namespace zen::rc
