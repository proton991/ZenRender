#include "ZenFoundation/Utils/Errors.h"
#include "ZenRender/Renderer/RendererServer.h"
#include "ZenRender/Renderer/ScenePipeline.h"
#include "ZenRender/Features/SceneInputs.h"
#include "ZenRender/Features/GI/VoxelGIRenderer.h"
#include "ZenRender/Features/SceneShadowRenderer.h"
#include "ZenRender/Features/SkyboxRenderer.h"
#include "ZenRender/Features/DeferredLightingRenderer.h"
#include "ZenRender/Features/LightingFeature.h"
#include "ZenRender/Features/GI/HybridGIRenderer.h"
#include "ZenRender/Features/GI/ComputeVoxelizer.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Runtime/ShaderProgram.h"
#include <algorithm>
#include <functional>

namespace zen::rc
{
RendererServer::RendererServer(RenderDevice& device, const RendererSettings& initialSettings) : m_device(device)
{
    ZEN_VERIFY_MSG(device.GetCurrentFrameRDG() != nullptr, "Initialize the render device before its renderer server");
    ZEN_VERIFY_MSG(device.m_pRendererServer == nullptr, "RendererServer is already initialized");

    RendererSettings initial = initialSettings;
    std::string      error;
    if (!ValidateRendererSettings(initial, error))
    {
        ZEN_LOG_WARN("Using renderer defaults. {}", error);
        initial = {};
    }

    m_giRequested               = initial.gi;
    m_giSettings                = m_giRequested;
    m_giSelectionReason         = ResolveVoxelGIAutomaticProvider(m_giSettings, device.GetGPUInfo());
    m_giAutomaticTier           = m_giSettings.optimal || m_giRequested.cone.rayProvider == VoxelGISettings::RayProvider::Auto;
    const VoxelGISettings& cone = m_giSettings.cone;
    const uint32_t         divisor = cone.screenProbeGI ? 1u : cone.pixelResolutionDivisor;
    ZEN_LOG_INFO("GI preset {}: {}; method={} tracing={} resolution_divisor={} denoiser={} shadows={}",
                 GetVoxelGIPresetName(GetVoxelGIPreset(m_giSettings)), m_giSelectionReason, GetGIMethodName(GetGIMethod(cone)),
                 GetGITracingName(GetGITracing(cone)), divisor == 0 ? std::string("auto") : std::to_string(divisor),
                 GetGIDenoiserName(GetGIDenoiser(cone)), GetGIShadowsName(GetGIShadows(cone)));

    m_lighting = MakeUnique<DeferredLightingRenderer>(&device);
    m_lighting->Init(initial.lightMarkers, initial.lightMarkerSize);
    m_skybox = MakeUnique<SkyboxRenderer>(&device);
    m_skybox->Init();
    CreateVoxelGIResources();
    m_shadows = MakeUnique<SceneShadowRenderer>(&device, m_giSettings.shadowMapResolution);
    SetRenderingSelection(initial.algorithm, initial.debug);
    m_frameRenderOption = m_renderOption;

    m_renderer          = MakeUnique<Renderer>(m_device.GetRDGContext());
    RenderPipeline pipeline;
    if (!CreateScenePipeline(pipeline) || !m_renderer->Configure(pipeline))
    {
        ZEN_LOG_ERROR("Failed to configure the scene pipeline: {}", m_renderer->GetError());
        m_renderer.Reset();
    }

    // Warm the supported programs registered for it before frames are queued; driver compilation
    // would otherwise stall the later frames that first use them. Unsupported programs are never
    // registered, so this compiles nothing the device cannot run.
    ShaderProgramManager& programs = device.GetShaderProgramManager();
    for (NameID name : programs.GetInitializationWarmups())
    {
        ShaderProgram* program = programs.RequestShaderProgram(name);

        if (program != nullptr && program->GetShader() != nullptr
            && m_device.GetOrCreateComputePipeline(program->GetShader()) == nullptr)
        {
            ZEN_LOG_WARN("Pipeline warmup failed for '{}'", name.CStr());
        }
    }
    device.m_pRendererServer = this;
}

RendererServer::~RendererServer()
{
    // Native rejection blocks normal reconfiguration. Terminal shutdown still
    // waits for outstanding users before releasing the feature owners.
    if (!m_device.PrepareForResourceReconfiguration())
    {
        m_device.WaitForPreviousFrames();
    }
    m_renderer.Reset();
    DestroyVoxelGIResources();
    m_shadows->Destroy();
    m_lighting->Destroy();
    m_skybox->Destroy();
    m_device.m_pRendererServer = nullptr;
}

namespace
{
// Scene services (including temporal updates) are currently shared by the server.
// A second instance could record against the same generation twice in one build.
struct ScenePreview
{
    HeapVector<NameID> used;
    RenderDiagnostic   problem;
    bool               presents{false};

    void operator()(NameID instance, const RenderFeatureType& type, bool conditional, bool requested, bool feedsResult)
    {
        if (problem.message.empty())
        {
            if (std::find(used.begin(), used.end(), type.name) != used.end())
            {
                problem = {instance, {}, "This scene service already has an instance in this view"};
            }
            else if (conditional && type.name != "Skybox")
            {
                problem = {instance, {}, "Cannot bypass a required scene service"};
            }
            else if (requested && type.name != "Presentation")
            {
                problem = {instance, "color", "A scene result cannot bypass Presentation"};
            }
            else if (!feedsResult)
            {
                problem = {instance, {}, "Connect this scene service to the presentation path or remove it"};
            }
            else if (type.name == "Presentation")
            {
                presents = requested;
                if (!requested)
                {
                    problem = {instance, "color", "Use Presentation.color as the scene result"};
                }
            }
            used.push_back(type.name);
        }
    }
};
} // namespace

bool RendererServer::ConfigureScenePipeline(const RenderPipeline& pipeline, RenderDiagnostic& diagnostic)
{
    diagnostic = {};
    RenderPipeline candidate;
    bool           valid = m_renderer && CreateScenePipeline(candidate);
    if (!valid)
    {
        diagnostic.message = "The scene renderer is unavailable";
    }
    else if (candidate.inputs.size() != pipeline.inputs.size() || pipeline.results.size() != 1)
    {
        diagnostic.message = "Scene preview needs the server's inputs and one presentation result";
        valid              = false;
    }
    for (const RenderPort& input : candidate.inputs)
    {
        if (valid && std::none_of(pipeline.inputs.begin(), pipeline.inputs.end(), [&input](const RenderPort& port) {
                return port.name == input.name && port.type == input.type && port.format == input.format;
            }))
        {
            diagnostic = {{}, input.name, "Missing or incompatible scene input"};
            valid      = false;
        }
    }
    if (valid)
    {
        // Only the server's registered native factories can receive its borrowed inputs.
        candidate.steps        = pipeline.steps;
        candidate.subgraphs    = pipeline.subgraphs;
        candidate.results      = pipeline.results;
        candidate.capabilities = pipeline.capabilities;
        ScenePreview preview;
        valid = candidate.Validate(diagnostic, {}, std::ref(preview));
        // Skybox initializes uncovered pixels. Debug is the sole writer in
        // diagnostic frames that skip lighting. Both must feed the final view.
        for (NameID required : {NameID("Skybox"), NameID("ToneMapping"), NameID("Debug")})
        {
            if (valid && preview.problem.message.empty()
                && std::find(preview.used.begin(), preview.used.end(), required) == preview.used.end())
            {
                preview.problem = {{}, "color", std::string("Scene preview requires ") + required.CStr()};
            }
        }
        if (valid && (!preview.problem.message.empty() || !preview.presents))
        {
            diagnostic = std::move(preview.problem);
            if (diagnostic.message.empty())
            {
                diagnostic.message = "The scene must end in Presentation";
            }
            valid = false;
        }
    }
    if (valid && !m_device.PrepareForResourceReconfiguration())
    {
        diagnostic.message = "Apply edits between frames, after the previous graph has finished";
        valid              = false;
    }
    if (valid && !m_renderer->Configure(candidate))
    {
        diagnostic = m_renderer->GetDiagnostic();
        valid      = false;
    }
    return valid;
}

void RendererServer::CreateVoxelGIResources()
{
    m_voxelizer = MakeUnique<ComputeVoxelizer>(&m_device);
    m_voxelizer->Init(m_giSettings.resolution);
    ZEN_VERIFY(
        m_voxelizer->Configure(m_giSettings.resolution, m_giSettings.averagedReflectance, m_giSettings.reflectanceBudgetBytes));
    m_voxelizer->SetRenderScene(m_pScene);
    m_voxelGI = MakeUnique<VoxelGIRenderer>(&m_device, m_voxelizer.Get(), &m_giSettings.cone);
    m_voxelGI->SetAutomaticTier(m_giAutomaticTier);
    m_voxelGI->SetRenderScene(m_pScene);
}

void RendererServer::DestroyVoxelGIResources()
{
    m_voxelGI->Destroy();
    m_voxelGI.Reset();
    m_voxelizer->Destroy();
    m_voxelizer.Reset();
}

bool RendererServer::PrecacheSceneView(const RenderView& view,
                                       RenderOverlay*    overlay,
                                       RHIViewport*      presentation,
                                       PipelineBatch*    batch)
{
    bool ready = m_renderer && m_pScene && m_skybox->PrepareEnvironment(m_pScene->GetEnvTexture());
    if (ready && m_renderOption == RenderOption::eVoxelGI && m_giSettings.cone.GetHardwareFeatureMask() != 0
        && GetHardwareTierUnavailableReason(m_giSettings.cone, m_device.GetGPUInfo()) == nullptr && m_voxelGI->Init())
    {
        // Build static acceleration structures while loading. The first scene frame uses the
        // same committed geometry generation, including any changes made after preparation.
        RenderGraph* graph = m_device.GetCurrentFrameRDG();
        ready              = graph && m_pScene->Update() && graph->Begin();
        if (ready)
        {
            // A tier fallback can still record visibility preparation. The actual frame rechecks readiness.
            m_voxelGI->BuildRayQueryGraph(*graph);
            ready = graph->End() && m_device.ExecuteRenderGraph(*graph);
            m_voxelGI->OnVisibilityGraphExecuted(ready ? RenderFrameResult::eSubmitted : RenderFrameResult::eFailed);
        }
    }
    if (ready)
    {
        // Compiling the view leaves temporal histories at their pre-frame generation.
        const RenderFrameResult result = PrepareOrDispatchView(view, overlay, true, presentation, nullptr, true, batch);
        ready                          = result == RenderFrameResult::eDeclined || result == RenderFrameResult::eSuspended;
    }
    ready = ready && m_device.PrepareForResourceReconfiguration();
    return ready;
}

RenderFrameResult RendererServer::DispatchRenderWorkloads(const RenderView& requestedView,
                                                          RenderOverlay*    overlay,
                                                          bool              drawScene,
                                                          RHIViewport*      presentation,
                                                          RDGDebugSnapshot* capture)
{
    return PrepareOrDispatchView(requestedView, overlay, drawScene, presentation, capture, false);
}

RenderFrameResult RendererServer::PrepareOrDispatchView(const RenderView& requestedView,
                                                        RenderOverlay*    overlay,
                                                        bool              drawScene,
                                                        RHIViewport*      presentation,
                                                        RDGDebugSnapshot* capture,
                                                        bool              precache,
                                                        PipelineBatch*    batch)
{
    presentation                = presentation != nullptr ? presentation : m_device.GetMainViewport();
    RenderView view             = requestedView;

    const bool presentationView = presentation != nullptr && view.color == presentation->GetColorBackBuffer();

    m_device.PrepareFrame(presentation);

    if (presentationView)
    {
        // Recreation can replace the native attachments after the caller captured its view.
        view.color  = presentation->GetColorBackBuffer();

        view.depth  = presentation->GetDepthStencilBackBuffer();

        view.width  = presentation->GetWidth();

        view.height = presentation->GetHeight();
    }

    const bool presentationReady = presentation == nullptr || presentation->GetColorBackBuffer() != nullptr;

    RenderFrameResult result     = presentationReady ? RenderFrameResult::eFailed : RenderFrameResult::eDeclined;

    const bool renderScene =
        drawScene && m_pScene != nullptr && view.color != nullptr && view.depth != nullptr && view.width > 0 && view.height > 0;

    bool visibilityRecorded = false;
    bool lightingRecorded   = false;
    bool giRecorded         = false;
    bool shadowsRecorded    = false;
    m_status.gpuCulling     = {};
    if (renderScene)
    {
        if (IsPreparingGI())
        {
            // Field construction continues on PBR frames; its temporary status is not a resource failure.
            m_status.fallbackReason.clear();
        }
        m_status.requested  = m_renderOption == RenderOption::eVoxelGI ? RenderAlgorithm::eVoxelGI : RenderAlgorithm::ePBR;
        m_frameRenderOption = m_status.fallbackReason.empty() ? m_renderOption : RenderOption::ePBR;
        m_debugDescription  = {};
        m_debugDescription.output = m_debug.output;
    }

    if (presentationReady && m_renderer && !m_device.AreSubmissionsBlocked() && (!renderScene || m_pScene->Update()))
    {
        if (renderScene || presentation || overlay)
        {
            SceneSelection selection{renderScene ? m_pScene : nullptr, m_debug};
            if (selection.UsesLighting() && view.CoversColorTarget())
            {
                selection.forwardTarget = LightingFeature::UsesForwardTarget(*m_lighting, *selection.scene);
            }
            const ScenePresentation output{presentation, overlay};
            const LightingResources lighting{*m_lighting, m_status.gpuCulling, lightingRecorded};
            const ShadowResources   shadows{*m_shadows, shadowsRecorded};
            const GIResources gi{*m_voxelGI, m_frameRenderOption, m_status.fallbackReason, visibilityRecorded, giRecorded};
            DebugOutputDescription* description = &m_debugDescription;
            SkyboxRenderer*         skybox      = m_skybox.Get();
            VoxelizerBase*          voxelizer   = m_voxelizer.Get();
            const bool        drawSkybox = selection.UsesLighting() || (renderScene && m_debug.output == DebugOutput::eVoxels);
            const RenderInput inputs[]{RenderInput::Bind("selection", selection),
                                       RenderInput::Bind("view", view),
                                       RenderInput::Bind("presentation", output),
                                       RenderInput::Bind("skybox", skybox),
                                       RenderInput::Bind("lighting", lighting),
                                       RenderInput::Bind("shadowResources", shadows),
                                       RenderInput::Bind("gi", gi),
                                       RenderInput::Bind("voxelizer", voxelizer),
                                       RenderInput::Bind("description", description),
                                       RenderInput::Bind("drawSkybox", drawSkybox)};
            FrameRequest      request{m_renderer.Get(), view.historyId, inputs, presentation};
            request.capture       = renderScene ? capture : nullptr;
            request.precache      = precache;
            request.pipelines     = batch;
            request.sceneDispatch = renderScene;
            result                = m_device.DispatchFrame(request);
        }
        else
        {
            result = m_device.DispatchFrame({});
        }
    }

    if (m_device.AreSubmissionsBlocked())
    {
        result = RenderFrameResult::eBlocked;
    }

    if (renderScene)
    {
        m_voxelizer->OnRenderGraphExecuted(result);
        m_skybox->OnRenderGraphExecuted(result);
    }
    // A diagnostic or a rejected build can skip culling altogether. In that
    // case the lighting service can still point to another view's history.
    if (lightingRecorded)
    {
        m_lighting->OnRenderGraphExecuted(result);
    }

    // Visibility preparation records work on PBR fallback frames as well.
    if (visibilityRecorded)
    {
        m_voxelGI->OnVisibilityGraphExecuted(result);
    }

    if (giRecorded)
    {
        m_voxelGI->OnRenderGraphExecuted(result);
    }

    if (shadowsRecorded)
    {
        m_shadows->OnRenderGraphExecuted(result);
    }

    if (renderScene && !precache && result != RenderFrameResult::eSubmitted)
    {
        m_debugDescription.available = false;

        m_debugDescription.reason =
            result == RenderFrameResult::eDeclined ? "Waiting for swapchain recreation." : "Frame submission failed.";
    }

    if (renderScene)
    {
        m_status.effective = m_frameRenderOption == RenderOption::eVoxelGI ? RenderAlgorithm::eVoxelGI : RenderAlgorithm::ePBR;
    }

    // Only the successfully prepared view may initialize its histories. This
    // separate upload must follow every owner's disposition of the precache.
    if (precache && !batch && lightingRecorded && result == RenderFrameResult::eDeclined)
    {
        HybridGIRenderer* hybrid = m_lighting->GetHybridGI();
        if (hybrid && hybrid->GetScreenProbeCount() != 0
            && !hybrid->InitializeScreenProbeHistories(*m_device.GetCurrentFrameRDG()))
        {
            result = RenderFrameResult::eFailed;
        }
    }

    // Frame owners above retain state as for any declined frame. Callers see the suspension,
    // which lasts until the surface returns and does not spend their decline budget.
    return result == RenderFrameResult::eDeclined && !presentationReady ? RenderFrameResult::eSuspended : result;
}

void RendererServer::SetRenderingSelection(RenderAlgorithm algorithm, const DebugSelection& selection)
{
    const RenderOption option = algorithm == RenderAlgorithm::eVoxelGI ? RenderOption::eVoxelGI : RenderOption::ePBR;

    if (m_renderOption != option || m_debug.output != selection.output)
    {
        ResetRenderingFailure();

        m_shadows->OnRenderGraphExecuted(RenderFrameResult::eFailed);
    }

    m_renderOption            = option;

    m_debug                   = selection;

    m_debugDescription        = {};

    m_debugDescription.output = selection.output;

    m_debugDescription.reason = "Waiting for the next rendered frame.";
}

void RendererServer::ResetRenderingFailure()
{
    m_status.fallbackReason.clear();
}

const char* RendererServer::GetGISelectionReason() const
{
    return GetGITierFallbackReason() != nullptr ? "hardware_failed_compute_fallback" : m_giSelectionReason;
}

const char* RendererServer::GetGITierFallbackReason() const
{
    return m_voxelGI->GetTierFallbackReason();
}

bool RendererServer::IsPreparingGI() const
{
    return m_renderOption == RenderOption::eVoxelGI && m_voxelGI->IsPreparingField();
}

bool RendererServer::IsRefiningGI() const
{
    return m_renderOption == RenderOption::eVoxelGI && m_voxelGI->IsRefiningField();
}

void RendererServer::SetRenderScene(SceneResources* pScene)
{
    ResetRenderingFailure();

    m_pScene                  = pScene;

    m_debugDescription        = {};

    m_debugDescription.output = m_debug.output;

    m_shadows->OnRenderGraphExecuted(RenderFrameResult::eFailed);

    m_lighting->InvalidateScene();

    m_voxelizer->SetRenderScene(pScene);

    m_voxelGI->SetRenderScene(pScene);
}

} // namespace zen::rc
