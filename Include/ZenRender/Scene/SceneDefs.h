#pragma once
#include "ZenRender/Features/Shared/VoxelGI.h"
#include "ZenRHI/DynamicRHI.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Scene/SceneData.h"

namespace zen::rc
{
struct GBufferDrawConstants
{
    uint32_t nodeIndex;
    uint32_t materialIndex;
};

inline NameID MaterialUVShaderName(NameID name, uint32_t uvSetCount)
{
    std::string specialized(name.CStr());
    if (uvSetCount == 2u)
    {
        specialized.insert(specialized.size() - 2u, "UV2");
    }
    return NameID(specialized);
}

struct DrawIndexedIndirectCommand
{
    uint32_t indexCount;
    uint32_t instanceCount;
    uint32_t firstIndex;
    int      vertexOffset;
    uint32_t firstInstance;
};

struct EnvTexture
{
    bool        authoredCubemaps{false};
    RHITexture* pSkybox{nullptr};
    RHITexture* pIrradiance{nullptr};
    RHITexture* pPrefiltered{nullptr};
    RHITexture* pLutBRDF{nullptr};
    RHISampler* pIrradianceSampler{nullptr};
    RHISampler* pPrefilteredSampler{nullptr};
    RHISampler* pLutBRDFSampler{nullptr};
    NameID      tag;

    bool IsComplete() const
    {
        bool valid = pIrradianceSampler != nullptr && pPrefilteredSampler != nullptr && pLutBRDFSampler != nullptr;

        for (RHITexture* texture : {pSkybox, pIrradiance, pPrefiltered, pLutBRDF})
        {
            valid = valid && texture != nullptr && texture->GetDefaultView() != nullptr;
        }

        return valid;
    }
};

enum class RenderOption : uint32_t
{
    eVoxelize = 0,
    ePBR      = 1,
    eVoxelGI  = 2,
    eMax      = 3
};

enum class DebugOutput : uint32_t
{
    eFinal,
    eDepth,
    eAlbedo,
    eNormal,
    eShadow,
    eVoxels,
    eVoxelSlice,
    eGIRawSky,
    eGIReconstructedSky,
    eGIHistoryLength,
    eGIHitMiss,
    eGIRejection,
    eGIFallback,
    eGIValidation,
    eGICache
};

struct DebugSelection
{
    DebugOutput output{DebugOutput::eFinal};
    bool        linearDepth{true};
    float       minimum{0.0f};
    float       maximum{10.0f};
    uint64_t    lightId{0}; // Configuration identity, resolved to a runtime LightId by the adapter.
    uint32_t    face{0};
    uint32_t    axis{2};
    uint32_t    slice{0};
    uint32_t    mip{0};
};

inline glm::uvec3 ResolveVoxelVolumeWorkgroupSize(const RHIGPUInfo& gpuInfo)
{
    // A bounded capability-based default, not a substitute for per-pass GPU profiling.
    glm::uvec3       size(ZEN_VOXEL_VOLUME_GROUP_SIZE);
    const glm::uvec3 candidates[] = {{8, 8, 8}, {8, 8, 4}, {8, 4, 4}};
    for (const glm::uvec3& candidate : candidates)
    {
        if (candidate.x <= gpuInfo.maxComputeWorkGroupSize[0] && candidate.y <= gpuInfo.maxComputeWorkGroupSize[1]
            && candidate.z <= gpuInfo.maxComputeWorkGroupSize[2]
            && candidate.x * candidate.y * candidate.z <= gpuInfo.maxComputeWorkGroupInvocations)
        {
            size = candidate;
            break;
        }
    }
    return size;
}

inline glm::uvec3 GetVoxelVolumeDispatchGroups(uint32_t dimension, const RHIGPUInfo& gpuInfo)
{
    const glm::uvec3 size = ResolveVoxelVolumeWorkgroupSize(gpuInfo);
    return (glm::uvec3(dimension) + size - 1u) / size;
}

inline bool SupportsHybridRayTracingPipeline(const RHIGPUInfo& gpuInfo)
{
    // Primary closest-hit lighting launches shadow rays, requiring a second recursion level.
    return gpuInfo.rayTracing.IsUsable() && gpuInfo.rayTracing.maxRayRecursionDepth >= 2;
}

enum class RayTransmissionMode
{
    Binary,
    Thin,
    Volume
};

} // namespace zen::rc
