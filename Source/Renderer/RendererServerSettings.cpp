#include "ZenFoundation/Utils/Errors.h"
#include "ZenRender/Renderer/RendererServer.h"
#include "ZenRender/Features/SceneShadowRenderer.h"
#include "ZenRender/Features/GI/VoxelizerBase.h"
#include "ZenRender/Scene/SceneResources.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include <cmath>

namespace zen::rc
{
bool ValidateRendererSettings(const RendererSettings& settings, std::string& error)
{
    error.clear();
    if (settings.algorithm > RenderAlgorithm::eVoxelGI || !ValidateVoxelGIRuntimeSettings(settings.gi))
    {
        error = "Invalid algorithm or GI settings. Grid sizes are 64, 128 or 256. Shadow maps are 128 to 2048.";
    }
    else if (settings.debug.output > DebugOutput::eGICache || !std::isfinite(settings.debug.minimum)
             || !std::isfinite(settings.debug.maximum) || settings.debug.maximum <= settings.debug.minimum
             || settings.debug.face >= 6 || settings.debug.axis >= 3 || settings.debug.mip != 0
             || (settings.debug.output == DebugOutput::eVoxelSlice && settings.debug.slice >= settings.gi.resolution))
    {
        error = "Invalid debug range or subresource. Surface voxels currently expose mip zero only.";
    }
    else if (!std::isfinite(settings.lightMarkerSize) || settings.lightMarkerSize <= 0.0f)
    {
        error = "Light marker size must be finite and positive.";
    }
    return error.empty();
}

bool RendererServer::ValidateShadowResources(const RendererSettings& settings, uint32_t faces) const
{
    const VoxelGISettings& gi = settings.gi.cone;

    // Scene-specific HW build failures are resolved before the frame's shadow-map Prepare().
    const bool maps = settings.debug.output == DebugOutput::eShadow
                   || (settings.algorithm == RenderAlgorithm::eVoxelGI && gi.shadows
                       && !gi.UsesRayShadows(m_device.GetGPUInfo().rayQuery.IsUsable()));

    return !maps || m_shadows->Preflight(settings.gi.shadowMapResolution, faces);
}

VoxelGIRuntimeSettings RendererServer::GetVoxelGISettings() const
{
    VoxelGIRuntimeSettings settings = GetEffectiveVoxelGISettings();

    settings.optimal                = false;

    if (m_giAutomaticTier)
    {
        settings.cone.rayProvider = VoxelGISettings::RayProvider::Auto;
    }
    return settings;
}

VoxelGIRuntimeSettings RendererServer::GetRequestedVoxelGISettings() const
{
    VoxelGIRuntimeSettings settings =
        (m_giRequested.optimal || m_giRequested.cone.pixelGather) ? m_giRequested : GetVoxelGISettings();

    settings.asyncCompute = m_device.IsAsyncComputeEnabled() ? AsyncComputeMode::eAuto : AsyncComputeMode::eDisabled;

    return settings;
}

VoxelGIRuntimeSettings RendererServer::GetEffectiveVoxelGISettings() const
{
    VoxelGIRuntimeSettings settings = m_giSettings;

    settings.asyncCompute           = m_device.IsAsyncComputeEnabled() ? AsyncComputeMode::eAuto : AsyncComputeMode::eDisabled;

    settings.cone                   = m_voxelGI->GetSettings();
    return settings;
}

GIResourceStatus RendererServer::ValidateVoxelGIResources(const VoxelGIRuntimeSettings& settings,
                                                          uint64_t&                     reflectanceBytes) const
{
    reflectanceBytes = settings.averagedReflectance ? GetVoxelReflectanceRequiredBytes(settings.resolution) : 0;

    GIResourceStatus status =
        ValidateVoxelGIRuntimeSettings(settings) ? GIResourceStatus::eSuccess : GIResourceStatus::eInvalidInput;

    if (status == GIResourceStatus::eSuccess && settings.averagedReflectance)
    {
        const uint64_t triangles = m_pScene != nullptr ? m_pScene->GetVoxelTriangleCount() : 0;

        status = ValidateVoxelReflectanceResources(settings.resolution, triangles, settings.reflectanceBudgetBytes, 0,
                                                   m_device.GetGPUInfo(), reflectanceBytes);
    }

    return status;
}

bool RendererServer::ApplyVoxelGISettings(const VoxelGIRuntimeSettings& requested, bool retryFailedResources)
{
    VoxelGIRuntimeSettings settings        = requested;
    const char*            selectionReason = ResolveVoxelGIAutomaticProvider(settings, m_device.GetGPUInfo());
    const bool             automatic = settings.optimal || requested.cone.rayProvider == VoxelGISettings::RayProvider::Auto;

    uint64_t reflectanceBytes        = 0;

    bool valid                       = ValidateVoxelGIResources(settings, reflectanceBytes) == GIResourceStatus::eSuccess
                                    && m_device.CanReconfigureResources();

    if (valid)
    {
        const VoxelGIRuntimeSettings previous = GetEffectiveVoxelGISettings();

        // Allocation failures stay latched between frames; only an explicit retry rebuilds a failed
        // voxelizer, so interactive cone edits never drain the GPU to repeat a failed allocation.
        const bool rebuild =
            RequiresVoxelGIRebuild(previous, settings) || (retryFailedResources && m_voxelizer->HasFailedInitialization());

        const bool resizeShadows = previous.shadowMapResolution != settings.shadowMapResolution;

        valid                    = m_device.SetAsyncCompute(settings.asyncCompute == AsyncComputeMode::eAuto);

        if (valid && (rebuild || resizeShadows))
        {
            valid = m_device.PrepareForResourceReconfiguration();
        }

        if (valid)
        {
            if (rebuild || resizeShadows || retryFailedResources)
            {
                ResetRenderingFailure();
            }

            if (rebuild)
            {
                DestroyVoxelGIResources();

                // A replacement voxelizer restarts its revision counter. Do not let it
                // collide with a cached shadow generation after pending geometry edits.
                m_shadows->OnRenderGraphExecuted(RenderFrameResult::eFailed);

                // Free retired allocations before planning/allocating the replacement budget.
                m_device.CollectCompletedResources();
            }

            m_giSettings        = settings;
            m_giRequested       = requested;
            m_giSelectionReason = selectionReason;
            m_giAutomaticTier   = automatic;

            if (rebuild)
            {
                CreateVoxelGIResources();
            }

            m_voxelGI->SetSettings(settings.cone);

            m_voxelGI->SetAutomaticTier(automatic);

            m_shadows->SetResolution(settings.shadowMapResolution);

            if (resizeShadows)
            {
                m_voxelGI->OnRenderGraphExecuted(RenderFrameResult::eFailed);
            }

            m_device.CollectCompletedResources();

            // GI edits apply every frame while a control is dragged; log resource changes only.
            if (rebuild || resizeShadows)
            {
                ZEN_LOG_INFO("Applied runtime GI settings: grid={}, resources={}", settings.resolution,
                             rebuild ? "recreated" : "retained");
            }
        }
    }

    return valid;
}
} // namespace zen::rc
