#pragma once
#include "ZenRender/Scene/RenderView.h"
#include "ZenRender/Renderer/RendererSettings.h"
#include "ZenRender/Features/GI/VoxelResourcePlanning.h"
#include "ZenRender/Features/DebugVisualization.h"
#include "ZenRender/Features/SceneCulling.h"
#include "ZenRender/Renderer/Renderer.h"

namespace zen
{
class RHIViewport;
}

namespace zen::rc
{
class RenderDevice;
class SkyboxRenderer;
class DeferredLightingRenderer;
class VoxelizerBase;
class VoxelGIRenderer;
class SceneShadowRenderer;
class SceneResources;
class PipelineBatch;
struct RDGDebugSnapshot;
class RenderOverlay;

struct RenderingStatus
{
    RenderAlgorithm    requested{RenderAlgorithm::ePBR};
    RenderAlgorithm    effective{RenderAlgorithm::ePBR};
    std::string        fallbackReason;
    SceneCullingResult gpuCulling;
};

class RendererServer
{
public:
    // The application owns this server. Construct after device and shader setup,
    // and release it before the borrowed device. The device supplies the initial
    // async compute mode. Invalid settings are logged and replaced by defaults.
    explicit RendererServer(RenderDevice& device, const RendererSettings& initialSettings = {});
    ~RendererServer();
    RendererServer(const RendererServer&)            = delete;
    RendererServer& operator=(const RendererServer&) = delete;

    // Render owner, between frames. Invalid edits leave the previous renderer and histories live.
    bool ConfigureScenePipeline(const RenderPipeline& pipeline, RenderDiagnostic& diagnostic);

    // Borrow the scene until the next call. Replace it between frames, after
    // retiring all GPU work using the old scene. Pass nullptr to detach.
    void SetRenderScene(SceneResources* pScene);

    // Scene targets are explicit. Presentation and UI use the native viewport separately.
    // drawScene=false keeps UI alive while the scene panel is hidden.
    bool PrecacheSceneView(const RenderView& view,
                           RenderOverlay*    overlay      = nullptr,
                           RHIViewport*      presentation = nullptr,
                           PipelineBatch*    batch        = nullptr);

    RenderFrameResult DispatchRenderWorkloads(const RenderView& view,
                                              RenderOverlay*    overlay      = nullptr,
                                              bool              drawScene    = true,
                                              RHIViewport*      presentation = nullptr,
                                              RDGDebugSnapshot* capture      = nullptr);

    DeferredLightingRenderer* RequestDeferredLightingRenderer() const
    {
        return m_lighting.Get();
    }

    SkyboxRenderer* RequestSkyboxRenderer() const
    {
        return m_skybox.Get();
    }

    VoxelizerBase* RequestVoxelizer() const
    {
        return m_voxelizer.Get();
    }

    VoxelGIRenderer* RequestVoxelGI() const
    {
        return m_voxelGI.Get();
    }
    // How the GI tier was chosen; "hardware_failed_compute_fallback" once an automatic HW tier moved to Compute.
    const char* GetGISelectionReason() const;
    // The persistent HW failure behind an automatic Compute fallback, or nullptr.
    const char* GetGITierFallbackReason() const;

    void SetRenderOption(RenderOption option)
    {
        if (m_renderOption != option)
        {
            ResetRenderingFailure();
        }

        m_renderOption      = option;
        m_frameRenderOption = option;
        m_debug.output      = option == RenderOption::eVoxelize ? DebugOutput::eVoxels : DebugOutput::eFinal;
    }

    void SetRenderingSelection(RenderAlgorithm algorithm, const DebugSelection& selection);

    const DebugOutputDescription& GetDebugOutputDescription() const
    {
        return m_debugDescription;
    }

    const DebugSelection& GetDebugSelection() const
    {
        return m_debug;
    }

    const RenderingStatus& GetRenderingStatus() const
    {
        return m_status;
    }

    void ResetRenderingFailure();

    RenderOption GetRenderOption() const
    {
        return m_frameRenderOption;
    }

    RenderOption GetRequestedRenderOption() const
    {
        return m_renderOption;
    }

    // Compute uses PBR plus environment lighting until the scene's distance field, built on the GPU in
    // bounded per-frame work, is ready (VoxelGIRenderer::IsPreparingField).
    bool IsPreparingGI() const;

    // The requested GI renders, but its distance field is still being completed
    // (VoxelGIRenderer::IsRefiningField). Measurements of converged GI wait for it.
    bool IsRefiningGI() const;

    // The applied configuration as explicit settings (optimal false), with an automatic provider reported
    // as Auto. A caller can edit and apply them, and the edits take effect.
    VoxelGIRuntimeSettings GetVoxelGISettings() const;

    // The settings as requested: the optimal configuration stays unresolved, so an unchanged request
    // compares equal. The editor's draft starts from these.
    VoxelGIRuntimeSettings GetRequestedVoxelGISettings() const;

    // The settings the renderer applies, with the optimal configuration and the provider resolved.
    VoxelGIRuntimeSettings GetEffectiveVoxelGISettings() const;

    // Read-only preflight: no waits, settings changes or resource allocation.
    GIResourceStatus ValidateVoxelGIResources(const VoxelGIRuntimeSettings& settings, uint64_t& reflectanceBytes) const;

    // Main/render thread between frames. Invalid inputs leave the current settings intact.
    // Structural changes synchronously retire the old resources, then rebuild lazily.
    // Pointers returned by RequestVoxelizer/RequestVoxelGI may change. A latched fallback
    // clears only when resources change or on an explicit retry, which also rebuilds a
    // voxelizer whose allocation failed; lighting-only edits keep it.
    bool ApplyVoxelGISettings(const VoxelGIRuntimeSettings& settings, bool retryFailedResources = false);

    // Preflight the proposed selection; active hardware shadows do not require map memory.
    bool ValidateShadowResources(const RendererSettings& settings, uint32_t faces) const;

private:
    RenderFrameResult PrepareOrDispatchView(const RenderView& view,
                                            RenderOverlay*    overlay,
                                            bool              drawScene,
                                            RHIViewport*      presentation,
                                            RDGDebugSnapshot* capture,
                                            bool              precache,
                                            PipelineBatch*    batch = nullptr);

    void DestroyVoxelGIResources();
    void CreateVoxelGIResources();

    RenderDevice&                       m_device;
    SceneResources*                     m_pScene{nullptr};
    UniquePtr<Renderer>                 m_renderer;
    UniquePtr<DeferredLightingRenderer> m_lighting;
    UniquePtr<SkyboxRenderer>           m_skybox;
    UniquePtr<VoxelizerBase>            m_voxelizer;
    UniquePtr<VoxelGIRenderer>          m_voxelGI;
    UniquePtr<SceneShadowRenderer>      m_shadows;

    RenderOption           m_renderOption{RenderOption::ePBR};
    RenderOption           m_frameRenderOption{RenderOption::ePBR};
    VoxelGIRuntimeSettings m_giSettings;
    VoxelGIRuntimeSettings m_giRequested; // Before ResolveVoxelGIAutomaticProvider.
    RenderingStatus        m_status;
    DebugSelection         m_debug;
    DebugOutputDescription m_debugDescription;
    const char*            m_giSelectionReason{"not_selected"};
    bool                   m_giAutomaticTier{false}; // Keep the requested Auto policy across live edits.
};
} // namespace zen::rc
