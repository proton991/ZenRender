#pragma once
#include "ZenRender/RDG/RDGAsyncCompute.h"
#include "ZenRender/Features/GI/VoxelGIRenderer.h"

namespace zen::rc
{
// Apply on the render/main thread between frame recordings. Resource changes may stall.
struct VoxelGIRuntimeSettings
{
    uint32_t         resolution{256};
    VoxelGISettings  cone;
    AsyncComputeMode asyncCompute{AsyncComputeMode::eDisabled};
    bool             averagedReflectance{false};
    uint64_t         reflectanceBudgetBytes{0};
    uint32_t         shadowMapResolution{1024};
    // The GI configuration (method, tracing, resolution, denoiser, shadow method) is chosen from
    // device capability whenever the settings are applied (ResolveVoxelGIAutomaticProvider). Lighting
    // content (intensity, light sources, diffuse/specular/reflection and cast-shadow toggles) is kept.
    // Editing a configuration field makes the settings custom (IsOptimalVoxelGIConfiguration).
    // Off by default so setups saved before this option keep their explicit configuration.
    bool optimal{false};

    bool operator==(const VoxelGIRuntimeSettings&) const = default;
};

// Custom keeps every configuration field as set; Optimal chooses them from device capability.
enum class VoxelGIPreset : uint32_t
{
    Custom,
    Optimal
};

// Automatic uses hardware when the requested tracing features are available, and Compute otherwise.
enum class GITracing : uint32_t
{
    Automatic,
    Compute,            // GPU-built distance field; direct shadows use shadow maps.
    RayQueries,         // Hardware ray queries from compute passes.
    RayTracingPipeline, // Hardware RT pipeline.
    Count
};

// The GI denoiser stages that run. Per-pixel methods use the ReLAX-style pixel denoiser; screen probes
// filter in probe space. Spatial includes the history repair; the output stabilizer needs both stages.
enum class GIDenoiser : uint32_t
{
    Spatiotemporal,
    Temporal,
    Spatial,
    Off,
    Count
};

// Direct-light visibility when shadows are cast. Ray-traced shadows need hardware RT and use maps on
// Compute. Reuse traces a 4x4 coarse grid and refines only receivers whose neighbours disagree; it needs
// the RT pipeline and otherwise traces every receiver.
enum class GIShadows : uint32_t
{
    ShadowMaps,
    RayTraced,
    RayTracedReuse,
    Count
};

// The methods and tiers the UI and help offer: screen probes and pixel gather, traced automatically, on Compute or
// on the RT pipeline. The other per-pixel methods and the ray-query tier stay as fallbacks (zero world-cache
// capacity, ray-query-only devices) and still load from configs and setups.
bool IsGIMethodOffered(GIMethod method);
bool IsGITracingOffered(GITracing tracing);

GIMethod GetGIMethod(const VoxelGISettings& settings);

const char* GetGIMethodName(GIMethod method); // Configuration value, e.g. "per-pixel-restir".

GITracing   GetGITracing(const VoxelGISettings& settings);
void        SetGITracing(VoxelGISettings& settings, GITracing tracing);
const char* GetGITracingName(GITracing tracing);

GIDenoiser  GetGIDenoiser(const VoxelGISettings& settings);
void        SetGIDenoiser(VoxelGISettings& settings, GIDenoiser denoiser);
const char* GetGIDenoiserName(GIDenoiser denoiser);

GIShadows   GetGIShadows(const VoxelGISettings& settings);
void        SetGIShadows(VoxelGISettings& settings, GIShadows shadows);
const char* GetGIShadowsName(GIShadows shadows);

// Why a method cannot run on a resolved tracing tier (Compute, RayQueries or RayTracingPipeline), or nullptr.
// An unavailable method still renders: ReSTIR is skipped, and cache methods trace exact hits.
const char* GetGIMethodUnavailableReason(GIMethod method, GITracing tracing);

// Why a tracing tier cannot run on this device, or nullptr. Automatic and Compute always run.
const char* GetGITracingUnavailableReason(GITracing tracing, const RHIGPUInfo& gpu);

// Optimal gathers screen probes at native resolution using the RT pipeline or the compute distance field.
// A forced hardware provider can use per-pixel ReSTIR on a ray-query-only device.
void      ApplyOptimalVoxelGIConfiguration(VoxelGIRuntimeSettings& settings, const RHIGPUInfo& gpu);
GITracing GetOptimalGITracing(bool rayQueries, bool rayTracingPipeline);
GIMethod  GetOptimalGIMethod(GITracing tracing);

// Copies the lighting content the optimal configuration keeps: indirect diffuse and its intensity and
// light sources, specular GI and reflections, cast shadows, async compute and the reflectance policy.
void CopyVoxelGIContent(const VoxelGIRuntimeSettings& source, VoxelGIRuntimeSettings& target);

// The optimal flag is set and every configuration field still has its optimal value; a forced provider
// may differ. A caller that edits a configuration field gets that configuration, even if the optimal flag is still set.
bool IsOptimalVoxelGIConfiguration(const VoxelGIRuntimeSettings& settings);

const char*   GetVoxelGIPresetName(VoxelGIPreset preset);
VoxelGIPreset GetVoxelGIPreset(const VoxelGIRuntimeSettings& settings);
// Optimal sets the flag and the configuration chosen for hardware RT, with the provider left automatic, and keeps
// the content; the device-specific choice happens when the settings are applied. Custom applies nothing (false).
bool ApplyVoxelGIPreset(VoxelGIPreset preset, VoxelGIRuntimeSettings& settings);
// Resolve the optimal configuration and inherited Auto requests from device capability: the HW tier where
// it can run (GetHardwareTierUnavailableReason), Compute otherwise. Explicit requests remain authoritative.
// Returns "explicit_provider", "ray_query_available" or the unavailable reason.
const char* ResolveVoxelGIAutomaticProvider(VoxelGIRuntimeSettings& settings, const RHIGPUInfo& gpu);

bool ValidateVoxelGIRuntimeSettings(const VoxelGIRuntimeSettings& settings);

bool RequiresVoxelGIRebuild(const VoxelGIRuntimeSettings& previous, const VoxelGIRuntimeSettings& next);

} // namespace zen::rc
