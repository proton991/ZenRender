#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenFoundation/Utils/Helpers.h"
#include "ZenFoundation/Utils/Errors.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <charconv>
#include <cstdlib>
#include <cstring>

namespace zen::rc
{
namespace
{
RHITextureCreateInfo MakeTextureInfo(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    RHITextureCreateInfo info{};

    info.type          = static_cast<RHITextureType>(format.dimension);

    info.format        = format.format;

    info.samples       = format.sampleCount;

    info.width         = format.width;

    info.height        = std::max(1u, format.height);

    info.depth         = std::max(1u, format.depth);

    info.arrayLayers   = format.arrayLayers;

    info.mipmaps       = format.mipmaps;

    info.mutableFormat = format.mutableFormat;

    info.tag           = name;

    if (hint.copyUsage)
    {
        info.usageFlags.SetFlags(RHITextureUsageFlagBits::eTransferSrc, RHITextureUsageFlagBits::eTransferDst);
    }

    return info;
}

size_t AlignBufferSize(size_t size, size_t alignment)
{
    alignment = std::max(size_t(1), alignment);

    ZEN_VERIFY_MSG(size <= std::numeric_limits<uint32_t>::max() - (alignment - 1), "Buffer size overflow");

    return (size + alignment - 1) / alignment * alignment;
}
} // namespace

RenderDevice::RenderDevice(UniquePtr<RHICommandListExecutor>&& executor,
                           bool                                asyncCompute,
                           RenderGraph::ShaderResolver         resolveShader) :
    RenderDevice(std::move(executor), asyncCompute, {}, std::move(resolveShader))
{}

RenderDevice::RenderDevice(UniquePtr<RHICommandListExecutor>&& executor,
                           bool                                asyncCompute,
                           std::filesystem::path               shaderDirectory,
                           RenderGraph::ShaderResolver         resolveShader) :
    m_pRHIExecutor(std::move(executor)),
    m_numFrames(m_pRHIExecutor ? m_pRHIExecutor->GetRuntime().frameState.GetNumFramesInFlight() : 0),
    m_asyncCompute(asyncCompute),
    m_shaderPrograms(*this, std::move(shaderDirectory)),
    m_frames(m_numFrames),
    m_stagingBufferManager(*this)
{
    ZEN_VERIFY_MSG(m_numFrames > 0 && m_numFrames <= RenderFrameState::kMaxFramesInFlight, "Invalid frame executor");
    m_frameState.Init(m_numFrames);

#if defined(ZEN_DEBUG)
    // A debug-only smoke hook shared by the editor and demo, without changing window size.
    const char* interval = std::getenv("ZEN_FORCE_VIEWPORT_RECREATION_INTERVAL");

    if (interval != nullptr)
    {
        const char* end                     = interval + std::strlen(interval);

        const std::from_chars_result parsed = std::from_chars(interval, end, m_forceRecreationInterval);

        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            m_forceRecreationInterval = 0;

            ZEN_LOG_ERROR("Invalid ZEN_FORCE_VIEWPORT_RECREATION_INTERVAL; expected an unsigned frame count");
        }
    }
#endif

    RDGContextOptions options;
    if (!resolveShader)
    {
        resolveShader = [this](NameID name) {
            const ShaderProgram* program = m_shaderPrograms.RequestShaderProgram(name);
            return program != nullptr ? program->GetShader() : nullptr;
        };
    }
    options.resolveShader    = std::move(resolveShader);
    options.asyncCompute     = m_asyncCompute;
    options.viewportResource = [this](const RHIResource* resource) {
        return IsViewportResource(resource);
    };
    options.recreationPending = [this](const RHIViewport* viewport) {
        return IsViewportRecreationPending(viewport);
    };
    options.requestRecreation = [this](RHIViewport* viewport) {
        SetViewportRecreationPending(viewport, true);
    };
    m_context = MakeUnique<RDGContext>(*m_pRHIExecutor, std::move(options));
    ZEN_VERIFY_MSG(m_context->IsValid(), "Unable to acquire RHI graph context");
    m_context->SetFrameNumber(GetFrameNumber(), &m_frames[GetCurrentFrameSlot()]);
}

void RenderDevice::Init(RHIViewport* viewport)
{
    ZEN_VERIFY_MSG(HasExecutor() && m_pUploadQueue == nullptr, "RenderDevice requires a live executor and a single Init");

    m_pUploadQueue = ZEN_NEW() StagingUploadQueue(this, &m_stagingBufferManager);

    m_frameRDG     = MakeUnique<RenderGraph>(*m_context, "frame_rdg");

    ZEN_VERIFY_MSG(ConfigureFrameGraphPool(m_numFrames), "Failed to configure the frame graph pool");

    m_pMainViewport = viewport;

    BeginFrame();
}

RenderDevice::~RenderDevice()
{
    RenderDevice::Destroy();
}

bool RenderDevice::PrepareForSceneReplacement()
{
    return PrepareForResourceReconfiguration() && GetRHI().ResetBindlessResources();
}

void RenderDevice::Destroy()
{
    ZEN_VERIFY_MSG(!m_pRendererServer, "Destroy the application renderer before the device");
    if (m_pRHIExecutor)
    {
        if (m_pUploadQueue != nullptr)
        {
            m_pUploadQueue->Flush();
        }

        WaitForPreviousFrames();

        m_frameRDG.Reset();

        if (m_pUploadQueue != nullptr)
        {
            m_pUploadQueue->Destroy();

            ZEN_DELETE(m_pUploadQueue);

            m_pUploadQueue = nullptr;
        }

        m_stagingBufferManager.Destroy();

        m_context->InvalidatePipelines();
        m_shaderPrograms.Destroy();

        for (HashMap<size_t, RHISampler*>::value_type& samplerEntry : m_samplerCache)
        {
            m_pRHIExecutor->DestroySampler(samplerEntry.second);
        }

        m_samplerCache.clear();

        for (RHIBuffer* buffer : m_buffers)
        {
            m_pRHIExecutor->DestroyBuffer(buffer);
        }

        m_buffers.clear();

        for (uint32_t i = 0; i < m_numFrames; ++i)
        {
            ProcessPendingFreeResources(static_cast<RenderFrameSlot>(i), true);
        }

        while (!m_viewports.empty())
        {
            DestroyViewport(m_viewports.back());
        }

        m_pMainViewport = nullptr;

        m_context.Reset();
        m_pRHIExecutor.Reset();
        m_frameActive     = false;
        m_frameWaitFailed = false;
    }
}

RenderFrameResult RenderDevice::ExecuteRenderGraph(RHIViewport* viewport, RDGDebugSnapshot* capture)
{
    RenderFrameResult result = RenderFrameResult::eFailed;

    PollFrameSubmissions(false);

    if (AreSubmissionsBlocked())
    {
        result = RenderFrameResult::eBlocked;
    }
    else if (IsViewportRecreationPending(viewport))
    {
        result = RenderFrameResult::eDeclined;
    }
    else if (m_frameRDG && m_frameActive && !m_frameWaitFailed)
    {
        RDGSubmitOptions options;
        // Offscreen frames return a native result. NextFrame closes their RHI frame.
        options.waitForSubmission = viewport == nullptr;
        options.capture           = capture;
        options.beforeRecord      = [this]() {
            return m_pUploadQueue == nullptr || m_pUploadQueue->Flush();
        };
        const RDGSubmission submission = m_context->Submit(*m_frameRDG, viewport, options);
        if (submission.IsQueued())
        {
            // SubmitFrame closes the native frame even if a later group fails.
            m_frameActive = false;
        }
        if (submission.IsSubmitted())
        {
            if (viewport && !submission.IsQueued())
            {
                EndFrame();
            }
            result = viewport && m_frameActive ? RenderFrameResult::eFailed : RenderFrameResult::eSubmitted;
        }
        else if (submission.GetStatus() == RDGSubmissionStatus::eDeclined)
        {
            result = RenderFrameResult::eDeclined;
        }
    }

    if (AreSubmissionsBlocked())
    {
        result = RenderFrameResult::eBlocked;
    }

#if defined(ZEN_DEBUG)
    if (viewport && result == RenderFrameResult::eSubmitted && m_forceRecreationInterval != 0
        && ++m_framesSinceRecreation >= m_forceRecreationInterval)
    {
        m_framesSinceRecreation = 0;

        SetViewportRecreationPending(viewport, true);

        ZEN_LOG_INFO("Forced viewport recreation after {} submitted frames", m_forceRecreationInterval);
    }
#endif

    return result;
}

RenderFrameResult RenderDevice::DispatchFrame(const FrameRequest& request)
{
    RenderFrameResult result   = RenderFrameResult::eFailed;
    Renderer*         renderer = request.renderer;
    if (request.presentation && !request.presentation->GetColorBackBuffer())
    {
        result = RenderFrameResult::eSuspended;
    }
    else if (m_frameRDG && m_frameActive && !m_frameWaitFailed && !AreSubmissionsBlocked())
    {
        const bool viewReady = !renderer || renderer->HasView(request.view) || renderer->AddView(request.view);
        if (!viewReady)
        {
            ZEN_LOG_ERROR("Failed to create view {}: {}", request.view, renderer->GetError());
        }
        else if (m_frameRDG->Begin())
        {
            m_frameRDG->SetSceneDispatch(request.sceneDispatch);
            if (renderer && !renderer->Build(*m_frameRDG, request.view, request.inputs))
            {
                ZEN_LOG_ERROR("Failed to build view {}: {}", request.view, renderer->GetError());
            }
            else if (m_frameRDG->End())
            {
                if (request.precache)
                {
                    result = PrecacheFrameGraph(request.pipelines) ? RenderFrameResult::eDeclined : RenderFrameResult::eFailed;
                }
                else
                {
                    result = ExecuteRenderGraph(request.presentation, request.capture);
                }
            }
        }
    }
    return AreSubmissionsBlocked() ? RenderFrameResult::eBlocked : result;
}

bool RenderDevice::PrecacheFrameGraph(PipelineBatch* batch)
{
    // Reuse the pipeline cache and frame resource pool without recording or submitting scene commands.
    const bool prepared = m_context->Prepare(*m_frameRDG, batch);
    const bool reset    = m_frameRDG->Reset();
    return prepared && reset;
}

void RenderDevice::PrepareFrame(RHIViewport* presentation)
{
    PollFrameSubmissions(false);

    // No resize event wakes a viewport that was created or left at zero native extent.
    if (presentation != nullptr && presentation->GetColorBackBuffer() == nullptr)
    {
        SetViewportRecreationPending(presentation, true);
    }

    ProcessDeferredViewportResize();
}

bool RenderDevice::PollFrameSubmissions(bool wait)
{
    const std::chrono::steady_clock::time_point start =
        wait ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool ready = m_context && m_context->Poll(wait);
    if (wait)
    {
        m_frameSubmissionWaitNS +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    }
    return ready && !AreSubmissionsBlocked();
}

void RenderDevice::FlushRHIThread()
{
    if (m_pRHIExecutor)
    {
        m_pRHIExecutor->FlushRHIThread();

        PollFrameSubmissions(true);
    }
}

bool RenderDevice::CanReconfigureResources() const
{
    const RDGExecutionState state = m_frameRDG.Get() != nullptr ? m_frameRDG->GetExecutionState() : RDGExecutionState::eIdle;

    return HasExecutor() && !AreSubmissionsBlocked() && state != RDGExecutionState::eBuilding
        && state != RDGExecutionState::eRecorded && state != RDGExecutionState::eExecuting;
}

bool RenderDevice::PrepareForResourceReconfiguration()
{
    bool valid = CanReconfigureResources();

    if (valid)
    {
        if (m_pUploadQueue != nullptr)
        {
            valid = m_pUploadQueue->Flush();
        }

        if (valid)
        {
            WaitForPreviousFrames();
        }

        valid = valid && !AreSubmissionsBlocked();

        if (valid && m_pUploadQueue != nullptr)
        {
            // Completion removes the staging queue's borrowed references before scene owners
            // and the upload graph's deferred imports are retired at this boundary.
            m_pUploadQueue->ReclaimResources();
        }

        if (valid && m_frameRDG.Get() != nullptr)
        {
            valid = m_frameRDG->Reset();
        }

        if (valid)
        {
            CollectCompletedResources();
        }
    }

    return valid;
}

bool RenderDevice::ReleaseFrameGraphPool()
{
    bool valid = PrepareForResourceReconfiguration();

    if (valid && m_frameRDG.Get() != nullptr)
    {
        valid = m_frameRDG->GetResourceManager()->TrimPool(true);

        if (valid)
        {
            CollectCompletedResources();
        }
    }

    return valid;
}

bool RenderDevice::SetAsyncCompute(bool enabled)
{
    bool valid = CanReconfigureResources();
    if (valid && enabled != m_asyncCompute)
    {
        valid = PrepareForResourceReconfiguration();
        if (valid)
        {
            m_asyncCompute = enabled;
            m_context->SetAsyncCompute(enabled);
        }
    }
    return valid;
}

RHIThreadMetrics RenderDevice::GetRHIThreadMetrics() const
{
    return m_pRHIExecutor ? m_pRHIExecutor->GetThreadMetrics() : RHIThreadMetrics{};
}

void RenderDevice::ProcessDeferredViewportResize()
{
    if (!m_recreateViewports.empty() && !AreSubmissionsBlocked())
    {
        // ResizeViewport updates the pending list as each viewport resolves.
        const HeapVector<RHIViewport*> pending = m_recreateViewports;

        for (RHIViewport* viewport : pending)
        {
            ResizeViewport(viewport, viewport->GetWidth(), viewport->GetHeight());
        }
    }
}

bool RenderDevice::IsViewportRecreationPending(const RHIViewport* viewport) const
{
    return std::find(m_recreateViewports.begin(), m_recreateViewports.end(), viewport) != m_recreateViewports.end();
}

void RenderDevice::SetViewportRecreationPending(RHIViewport* viewport, bool pending)
{
    const HeapVector<RHIViewport*>::iterator it = std::find(m_recreateViewports.begin(), m_recreateViewports.end(), viewport);

    const bool listed                           = it != m_recreateViewports.end();

    if (listed && !pending)
    {
        m_recreateViewports.erase(it);
    }
    else if (!listed && pending && viewport != nullptr)
    {
        m_recreateViewports.push_back(viewport);
    }
}

bool RenderDevice::ExecuteRenderGraph(RenderGraph& graph, ResourceRetirement* retirement)
{
    bool executed = false;
    if (retirement)
    {
        *retirement = {};
    }
    if (m_frameWaitFailed || !m_pUploadQueue || m_submissionBlocked)
    {
        ZEN_LOG_ERROR("RenderDevice: offscreen graph execution requires an initialized device and a usable frame slot");
    }
    else
    {
        RDGSubmitOptions options;
        options.waitForSubmission = retirement == nullptr;
        if (!m_resolvingStagingFlush)
        {
            options.beforeRecord = [this]() {
                return m_pUploadQueue->Flush();
            };
        }
        const RDGSubmission result = m_context->Submit(graph, nullptr, options);
        if (retirement)
        {
            *retirement = result.Retirement();
        }
        executed = result.IsSubmitted();
    }
    return executed;
}

void RenderDevice::InvalidateRDGPassCompilerForResize()
{
    m_context->InvalidatePipelines(m_frameRDG.Get());
}

void RenderDevice::InvalidateExternalTextureState(RHITexture* texture)
{
    m_context->InvalidateExternalState(texture);
}

void RenderDevice::InvalidateExternalBufferState(RHIBuffer* buffer)
{
    m_context->InvalidateExternalState(buffer);
}

bool RenderDevice::ResolveStagingFlushAction(StagingFlushAction action, StagingBufferManager* manager)
{
    bool returnValue{};

    if (action == StagingFlushAction::eNone)
    {
        returnValue = true;
    }
    else if (action == StagingFlushAction::eFailed || m_resolvingStagingFlush)
    {
        returnValue = false;
    }
    else
    {
        m_resolvingStagingFlush = true;

        if (m_pUploadQueue != nullptr)
        {
            m_pUploadQueue->Flush();
        }

        const RHISubmissionResult result = m_pRHIExecutor->FlushAllGPUCommands();

        StampOutgoingFrameSerials();

        m_submissionBlocked     |= result == RHISubmissionResult::eFatal;

        const bool completed     = !m_submissionBlocked && result == RHISubmissionResult::eSuccess
                                && (manager != nullptr ? manager : &m_stagingBufferManager)->WaitForSubmittedAllocations();

        m_resolvingStagingFlush  = false;

        returnValue              = completed;
    }

    return returnValue;
}

RHITexture* RenderDevice::CreateTextureColorRT(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    RHITextureCreateInfo info = MakeTextureInfo(format, hint, name);

    info.usageFlags.SetFlags(RHITextureUsageFlagBits::eColorAttachment, RHITextureUsageFlagBits::eSampled);

    return m_pRHIExecutor->CreateTexture(info);
}

RHITexture* RenderDevice::CreateTextureDepthStencilRT(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    RHITextureCreateInfo info = MakeTextureInfo(format, hint, name);

    info.usageFlags.SetFlags(RHITextureUsageFlagBits::eDepthStencilAttachment, RHITextureUsageFlagBits::eSampled);

    return m_pRHIExecutor->CreateTexture(info);
}

RHITexture* RenderDevice::CreateTextureStorage(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    RHITextureCreateInfo info = MakeTextureInfo(format, hint, name);

    info.usageFlags.SetFlags(RHITextureUsageFlagBits::eStorage, RHITextureUsageFlagBits::eSampled);

    return m_pRHIExecutor->CreateTexture(info);
}

RHITexture* RenderDevice::CreateTextureSampled(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    RHITextureCreateInfo info = MakeTextureInfo(format, hint, name);

    info.usageFlags.SetFlag(RHITextureUsageFlagBits::eSampled);

    return m_pRHIExecutor->CreateTexture(info);
}

RHITexture* RenderDevice::CreateTextureDummy(const TextureFormat& format, TextureUsageHint hint, NameID name)
{
    return CreateTextureSampled(format, hint, name);
}

RHITextureView* RenderDevice::CreateTextureView(RHITexture* texture, const TextureViewFormat& format, NameID name)
{
    ZEN_VERIFY_MSG(texture != nullptr, "Cannot create a view of a null texture");

    RHITextureViewCreateInfo info{};

    info.format         = format.format == DataFormat::eUndefined ? texture->GetFormat() : format.format;

    info.type           = static_cast<RHITextureType>(format.dimension);

    info.arrayLayers    = format.arrayLayers;

    info.mipLevels      = format.mipmaps;

    info.baseMipLevel   = format.baseMipLevel;
    info.baseArrayLayer = format.baseArrayLayer;
    info.arrayView      = format.arrayView;
    info.components     = format.components;

    info.tag            = name;

    ZEN_VERIFY_MSG(info.arrayLayers > 0 && uint64_t(info.baseArrayLayer) + info.arrayLayers <= texture->GetArrayLayers()
                       && info.mipLevels > 0 && uint64_t(info.baseMipLevel) + info.mipLevels <= texture->GetNumMipmaps(),
                   "Invalid texture view range");

    return m_pRHIExecutor->CreateTextureView(texture, info);
}

void RenderDevice::DestroyTexture(RHITexture* texture)
{
    if (texture != nullptr)
    {
        m_frames[GetCurrentFrameSlot()].texturesPendingFree.push_back(texture);

        StampOutgoingFrameSerials();
    }
}

bool RenderDevice::UpdateBuffer(RHIBuffer* buffer, uint32_t size, const uint8_t* data, uint32_t offset)
{
    return UpdateBufferInternal(buffer, offset, size, data);
}

void RenderDevice::UpdateTexture(RHITexture*                            texture,
                                 VectorView<RHIBufferTextureCopyRegion> regions,
                                 uint32_t                               dataSize,
                                 const uint8_t*                         data)
{
    ZEN_VERIFY_MSG(m_pUploadQueue != nullptr, "RenderDevice must be initialized before texture uploads");

    m_pUploadQueue->EnqueueTexture(texture, regions, dataSize, data);
}

RHIBuffer* RenderDevice::CreateInitializedBuffer(const RHIBufferCreateInfo& info,
                                                 uint32_t                   dataSize,
                                                 const uint8_t*             data,
                                                 bool                       padData)
{
    RHIBuffer* buffer = CreateBuffer(info);

    if (buffer != nullptr)
    {
        m_buffers.push_back(buffer);

        const bool initialized =
            padData ? InitializeBufferData(buffer, dataSize, data) : UpdateBufferInternal(buffer, 0, dataSize, data);

        if (!initialized)
        {
            DestroyBuffer(buffer);

            buffer = nullptr;
        }
    }

    return buffer;
}

bool RenderDevice::InitializeBufferData(RHIBuffer* buffer, uint32_t dataSize, const uint8_t* data)
{
    bool initialized = buffer != nullptr;

    if (initialized && data != nullptr && dataSize > 0)
    {
        const uint32_t size = static_cast<uint32_t>(buffer->GetRequiredSize());

        // Assemble only the final aligned word and padding, never read beyond caller data.
        const uint32_t prefix = dataSize & ~uint32_t(3);

        if (prefix != 0)
        {
            initialized = UpdateBufferInternal(buffer, 0, prefix, data);
        }

        if (initialized && prefix < size)
        {
            HeapVector<uint8_t> tail(size - prefix);

            std::memcpy(tail.data(), data + prefix, dataSize - prefix);

            initialized = UpdateBufferInternal(buffer, prefix, static_cast<uint32_t>(tail.size()), tail.data());
        }
    }

    return initialized;
}

bool RenderDevice::UpdateBufferInternal(RHIBuffer* buffer, uint32_t offset, uint32_t size, const uint8_t* data)
{
    bool initialized = buffer != nullptr;

    if (initialized && data != nullptr && size > 0)
    {
        ZEN_VERIFY_MSG(m_pUploadQueue != nullptr, "RenderDevice must be initialized before buffer uploads");

        initialized = m_pUploadQueue->EnqueueBuffer(buffer, offset, size, data);
    }

    return initialized;
}

void RenderDevice::DestroyBuffer(RHIBuffer* buffer)
{
    if (buffer != nullptr)
    {
        HeapVector<RHIBuffer*>::iterator it = std::find(m_buffers.begin(), m_buffers.end(), buffer);

        if (it != m_buffers.end())
        {
            m_buffers.erase(it);
        }

        m_frames[GetCurrentFrameSlot()].buffersPendingFree.push_back(buffer);

        StampOutgoingFrameSerials();
    }
}

void RenderDevice::DeferReleaseResource(RHIResource* resource)
{
    m_context->DeferReleaseResource(resource);
}

RHIPipeline* RenderDevice::GetOrCreateGfxPipeline(const RHIGfxPipelineStates&                            states,
                                                  RHIShader*                                             shader,
                                                  const RHIRenderingLayout*                              layout,
                                                  const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    return m_context->GetOrCreateGfxPipeline(states, shader, layout, constants);
}

RHIPipeline* RenderDevice::GetOrCreateComputePipeline(RHIShader* shader)
{
    return m_context->GetOrCreateComputePipeline(shader);
}

RHIPipeline* RenderDevice::GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info)
{
    return m_context->GetOrCreateRayTracingPipeline(info);
}

RHIViewport* RenderDevice::CreateViewport(zen::RHIWindowHandle window, uint32_t width, uint32_t height, bool vsync)
{
    RHIViewport* viewport = m_pRHIExecutor->CreateViewport(window, width, height, vsync);

    if (viewport != nullptr)
    {
        m_viewports.push_back(viewport);
    }

    return viewport;
}

void RenderDevice::DestroyViewport(RHIViewport* viewport)
{
    if (viewport != nullptr)
    {
        WaitForPreviousFrames();

        InvalidateExternalTextureState(viewport->GetColorBackBuffer());

        InvalidateExternalTextureState(viewport->GetDepthStencilBackBuffer());

        HeapVector<RHIViewport*>::iterator it = std::find(m_viewports.begin(), m_viewports.end(), viewport);

        if (it != m_viewports.end())
        {
            m_viewports.erase(it);
        }

        SetViewportRecreationPending(viewport, false);

        if (m_pMainViewport == viewport)
        {
            m_pMainViewport = nullptr;
        }

        m_pRHIExecutor->DestroyViewport(viewport);
    }
}

void RenderDevice::ResizeViewport(RHIViewport* viewport, uint32_t width, uint32_t height)
{
    // A surface with no extent cannot produce images, so polling it must not drain frames.
    if (viewport != nullptr && width != 0 && height != 0
        && (IsViewportRecreationPending(viewport) || viewport->GetWidth() != width || viewport->GetHeight() != height
            || viewport->NeedsRecreation())
        && viewport->CanRecreate())
    {
        if (m_pUploadQueue != nullptr)
        {
            m_pUploadQueue->Flush();
        }

        WaitForPreviousFrames();

        if (!AreSubmissionsBlocked())
        {
            InvalidateRDGPassCompilerForResize();

            InvalidateExternalTextureState(viewport->GetColorBackBuffer());

            InvalidateExternalTextureState(viewport->GetDepthStencilBackBuffer());

            viewport->Resize(width, height);

            SetViewportRecreationPending(viewport, viewport->NeedsRecreation());
        }
    }
}

void RenderDevice::ProcessViewportResize(uint32_t width, uint32_t height)
{
    if ((width != 0) && (height != 0))
    {
        ResizeViewport(m_pMainViewport, width, height);
    }
}

void RenderDevice::WaitForPreviousFrames()
{
    PollFrameSubmissions(true);

    const RHISubmissionResult result = m_pRHIExecutor->FlushAllGPUCommands();

    StampOutgoingFrameSerials();

    m_submissionBlocked |= result == RHISubmissionResult::eFatal;

    m_pRHIExecutor->WaitDeviceIdle();

    m_context->Poll();
}

void RenderDevice::StampOutgoingFrameSerials()
{
    FrameSlot& frame          = m_frames[GetCurrentFrameSlot()];

    ResourceRetirement latest = CaptureResourceRetirement();

    frame.retirement.Extend(latest);
}

void RenderDevice::CollectCompletedResources()
{
    if (m_pRHIExecutor)
    {
        m_pRHIExecutor->PollGPUProgress();
    }

    PollFrameSubmissions(false);

    for (uint32_t slot = 0; slot < m_numFrames; ++slot)
    {
        ProcessPendingFreeResources(static_cast<RenderFrameSlot>(slot));
    }

    m_context->Poll();
}

void RenderDevice::ProcessPendingFreeResources(RenderFrameSlot slot, bool ignoreCompletionGate)
{
    // A failed native call can leave work in use without an accepted serial. Retain owners
    // until Destroy has waited for the device, rather than trusting incomplete serial history.
    if (ignoreCompletionGate || (!AreSubmissionsBlocked() && !m_frames[ToIndex(slot)].submission.IsValid()))
    {
        FrameSlot& frame = m_frames[ToIndex(slot)];

        if (ignoreCompletionGate || IsResourceRetired(frame.retirement))
        {
            for (RHIBuffer* buffer : frame.buffersPendingFree)
            {
                if (buffer->GetRefCount() == 1)
                {
                    InvalidateExternalBufferState(buffer);
                }

                m_pRHIExecutor->DestroyBuffer(buffer);
            }

            for (RHITexture* texture : frame.texturesPendingFree)
            {
                if (texture->GetRefCount() == 1)
                {
                    InvalidateExternalTextureState(texture);
                }

                m_pRHIExecutor->DestroyTexture(texture);
            }

            for (RHIResource* resource : frame.resourcesPendingRelease)
            {
                // Owner retirement must not erase hazards while a replayable graph retains the object.
                if (resource->GetRefCount() == 1)
                {
                    if (resource->GetResourceType() == RHIResourceType::eBuffer)
                    {
                        InvalidateExternalBufferState(static_cast<RHIBuffer*>(resource));
                    }
                    else if (resource->GetResourceType() == RHIResourceType::eTexture)
                    {
                        InvalidateExternalTextureState(static_cast<RHITexture*>(resource));
                    }
                }

                resource->ReleaseReference();
            }

            frame.resourcesPendingRelease.clear();

            frame.buffersPendingFree.clear();

            frame.texturesPendingFree.clear();

            frame.retirement = {};
        }
    }
}

void RenderDevice::NextFrame()
{
    PollFrameSubmissions(false);

    ProcessDeferredViewportResize();

    if (m_frameWaitFailed)
    {
        BeginFrame(); // Retry the same slot; its resources are still in flight.
    }
    else
    {
        EndFrame();

        if ((!m_frameActive) && (!AreSubmissionsBlocked()))
        {
            m_frameState.Advance();
            m_context->SetFrameNumber(GetFrameNumber(), &m_frames[GetCurrentFrameSlot()]);

            BeginFrame();
        }
    }
}

bool RenderDevice::ConfigureFrameGraphPool(uint32_t framesInFlight)
{
    // Each frame in flight alternates between its own transient set, so the working set spans
    // those frames; keeping it pooled avoids recreating render targets and their descriptors.
    RDGPoolConfig framePool;

    framePool.steadyBuilds = framesInFlight;

    return m_frameRDG->GetResourceManager()->SetPoolConfig(framePool);
}

bool RenderDevice::WaitForFrameSlot(RenderFrameSlot frameSlot)
{
    FrameSlot& frame = m_frames[ToIndex(frameSlot)];

    frame.retirement.Resolve();

    if (frame.submission.IsValid() || !frame.retirement.pending.empty())
    {
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

        if (frame.submission.IsValid())
        {
            frame.submission.Wait();
        }

        frame.retirement.Wait();

        // Confirm this slot's results without waiting for newer frames or uploads.
        PollFrameSubmissions(false);

        m_frameSubmissionWaitNS +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    }

    bool ready = !AreSubmissionsBlocked() && frame.retirement.Resolve();

    for (size_t i = 0; i < RHICompletionSet::kQueueCount; ++i)
    {
        const RHICommandContextType queue = static_cast<RHICommandContextType>(i);

        const uint64_t serial             = frame.retirement.requiredSerials.Get(queue);

        if (ready && !m_pRHIExecutor->WaitForCompletion(queue, serial))
        {
            ZEN_LOG_ERROR("RenderDevice: frame slot {} cannot reuse queue {} serial {}", ToIndex(frameSlot), uint32_t(queue),
                          serial);

            m_frameWaitFailed = true;

            ready             = false;
        }
    }

    return ready && !AreSubmissionsBlocked();
}

void RenderDevice::BeginFrame()
{
    PollFrameSubmissions(false);

    if (!m_frameActive && !AreSubmissionsBlocked())
    {
        const RenderFrameSlot slot = m_frameState.GetFrameSlot();

        bool ready                 = WaitForFrameSlot(slot);

        // Each frame slot keeps its own transient render-target set, so device memory holds one
        // set per frame in flight (about 1.9 GB per set at 4K). Under device-memory pressure the
        // oldest other frame is also retired before this one is built: its set returns to the
        // graph pool and one set is trimmed, which avoids paging the rest of the working set.
        // GPU-bound throughput is unchanged, since the CPU then waits only for work that precedes
        // the frame the GPU is executing. The mode stays on to avoid oscillating at the threshold.
        if (ready && m_numFrames >= 3 && m_frameRDG && !m_memoryLimitedFrames && GetGPUMemoryStats().IsUnderPressure())
        {
            // A frame now reuses the set of the frame two builds earlier, and the unused set
            // ages out of the steady working set so trimming can release it.
            m_memoryLimitedFrames = ConfigureFrameGraphPool(m_numFrames - 1);

            if (m_memoryLimitedFrames)
            {
                ZEN_LOG_WARN("RenderDevice: device memory is under pressure; keeping {} frames in flight", m_numFrames - 1);
            }
        }

        if (ready && m_memoryLimitedFrames)
        {
            ready = WaitForFrameSlot(static_cast<RenderFrameSlot>((ToIndex(slot) + 1) % m_numFrames));
        }

        if (ready)
        {
            if (m_pUploadQueue != nullptr)
            {
                m_pUploadQueue->ReclaimResources();
            }

            ProcessPendingFreeResources(slot);

            m_stagingBufferManager.Reclaim();

            // Only evict cached graph resources at a frame boundary. In-flight,
            // exported and active resources keep their existing serial protection.
            // The working set of every frame slot stays pooled: evicting it would only rebuild
            // the same targets next frame while the retired copies still await their serials.
            // Memory-limited frames keep trimming until the unused set has been released.
            if (m_frameRDG && (m_memoryLimitedFrames || GetGPUMemoryStats().IsUnderPressure()))
            {
                m_frameRDG->GetResourceManager()->TrimIdlePoolEntries();
            }

            m_pRHIExecutor->BeginFrame();

            m_frameActive     = true;

            m_frameWaitFailed = false;
        }
    }
}

RHIBuffer* RenderDevice::CreateBuffer(const RHIBufferCreateInfo& info)
{
    return m_pRHIExecutor->CreateBuffer(info);
}

uint64_t RenderDevice::GetBufferAllocationSize(const RHIBufferCreateInfo& info)
{
    return m_pRHIExecutor->GetBufferAllocationSize(info);
}

RHITexture* RenderDevice::CreateTexture(const RHITextureCreateInfo& info)
{
    return m_pRHIExecutor->CreateTexture(info);
}

RHICompletionSet RenderDevice::GetSubmittedSerials() const
{
    return m_pRHIExecutor->GetSubmittedSerials();
}

RHICompletionSet RenderDevice::GetCachedCompletedSerials() const
{
    return m_pRHIExecutor->GetCachedCompletedSerials();
}

ResourceRetirement RenderDevice::CaptureResourceRetirement()
{
    return m_context->CaptureResourceRetirement();
}

bool RenderDevice::IsResourceRetired(const ResourceRetirement& requirement) const
{
    return !m_submissionBlocked && m_context->IsResourceRetired(requirement);
}

bool RenderDevice::IsViewportResource(const RHIResource* resource) const
{
    bool found = false;

    if (resource != nullptr)
    {
        if (m_pMainViewport != nullptr)
        {
            found =
                resource == m_pMainViewport->GetColorBackBuffer() || resource == m_pMainViewport->GetDepthStencilBackBuffer();
        }

        for (RHIViewport* viewport : m_viewports)
        {
            found |= resource == viewport->GetColorBackBuffer() || resource == viewport->GetDepthStencilBackBuffer();
        }
    }

    return found;
}

void RenderDevice::EndFrame()
{
    if (m_frameActive && !AreSubmissionsBlocked() && (!m_pUploadQueue || m_pUploadQueue->Flush()))
    {
        const RHISubmissionResult result = m_pRHIExecutor->FlushAllGPUCommands();

        StampOutgoingFrameSerials();

        m_submissionBlocked |= result == RHISubmissionResult::eFatal;

        if (result == RHISubmissionResult::eSuccess)
        {
            m_pRHIExecutor->EndFrame();

            m_frameActive = false;
        }
    }
}

RHIBuffer* RenderDevice::CreateVertexBuffer(uint32_t dataSize, const uint8_t* pData)
{
    RHIFlags<RHIBufferUsageFlagBits> usages;

    usages.SetFlag(RHIBufferUsageFlagBits::eVertexBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
    if (GetGPUInfo().rayQuery.IsUsable())
    {
        usages.SetFlag(RHIBufferUsageFlagBits::eAccelerationStructureInput);
        if (GetGPUInfo().rayQuery.bufferDeviceAddress)
        {
            usages.SetFlag(RHIBufferUsageFlagBits::eDeviceAddress);
        }
    }

    RHIBufferCreateInfo createInfo{};

    createInfo.size         = dataSize;

    createInfo.usageFlags   = usages;

    createInfo.allocateType = RHIBufferAllocateType::eGPU;

    return CreateInitializedBuffer(createInfo, dataSize, pData, false);
}

RHIBuffer* RenderDevice::CreateIndexBuffer(uint32_t dataSize, const uint8_t* pData)
{
    RHIFlags<RHIBufferUsageFlagBits> usages;

    usages.SetFlag(RHIBufferUsageFlagBits::eIndexBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
    if (GetGPUInfo().rayQuery.IsUsable())
    {
        usages.SetFlag(RHIBufferUsageFlagBits::eAccelerationStructureInput);
        if (GetGPUInfo().rayQuery.bufferDeviceAddress)
        {
            usages.SetFlag(RHIBufferUsageFlagBits::eDeviceAddress);
        }
    }

    RHIBufferCreateInfo createInfo{};

    createInfo.size         = dataSize;

    createInfo.usageFlags   = usages;

    createInfo.allocateType = RHIBufferAllocateType::eGPU;

    return CreateInitializedBuffer(createInfo, dataSize, pData, false);
}

RHIBuffer* RenderDevice::CreateUniformBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName)
{
    RHIFlags<RHIBufferUsageFlagBits> usages;

    usages.SetFlag(RHIBufferUsageFlagBits::eUniformBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);

    uint32_t paddedSize = PadUniformBufferSize(dataSize);

    RHIBufferCreateInfo createInfo{};

    createInfo.size         = paddedSize;

    createInfo.usageFlags   = usages;

    createInfo.allocateType = RHIBufferAllocateType::eGPU;

    createInfo.tag          = bufferName;

    return CreateInitializedBuffer(createInfo, dataSize, pData, true);
}

RHIBuffer* RenderDevice::CreateStorageBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName)
{
    RHIFlags<RHIBufferUsageFlagBits> usages;

    usages.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);

    uint32_t paddedSize = PadStorageBufferSize(dataSize);

    RHIBufferCreateInfo createInfo{};

    createInfo.size         = paddedSize;

    createInfo.usageFlags   = usages;

    createInfo.allocateType = RHIBufferAllocateType::eGPU;

    createInfo.tag          = bufferName;

    return CreateInitializedBuffer(createInfo, dataSize, pData, true);
}

RHIBuffer* RenderDevice::CreateIndirectBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName)
{
    RHIFlags<RHIBufferUsageFlagBits> usages;

    usages.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eIndirectBuffer);

    usages.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);

    uint32_t paddedSize = PadStorageBufferSize(dataSize);

    RHIBufferCreateInfo createInfo{};

    createInfo.size         = paddedSize;

    createInfo.usageFlags   = usages;

    createInfo.allocateType = RHIBufferAllocateType::eGPU;

    createInfo.tag          = bufferName;

    return CreateInitializedBuffer(createInfo, dataSize, pData, true);
}

size_t RenderDevice::PadUniformBufferSize(size_t size)
{
    return AlignBufferSize(size, m_pRHIExecutor->QueryGPUInfo().uniformBufferAlignment);
}

size_t RenderDevice::PadStorageBufferSize(size_t size)
{
    return AlignBufferSize(size, m_pRHIExecutor->QueryGPUInfo().storageBufferAlignment);
}

RHISampler* RenderDevice::CreateSampler(const RHISamplerCreateInfo& samplerInfo)
{
    const size_t samplerHash = CalcSamplerHash(samplerInfo);

    RHISampler* sampler      = nullptr;

    if (m_samplerCache.contains(samplerHash))
    {
        sampler = m_samplerCache[samplerHash];
    }
    else
    {
        sampler = m_pRHIExecutor->CreateSampler(samplerInfo);

        if (sampler != nullptr)
        {
            m_samplerCache.emplace(samplerHash, sampler);
        }
    }

    return sampler;
}

size_t RenderDevice::CalcSamplerHash(const RHISamplerCreateInfo& info)
{
    using namespace zen::util;

    std::size_t seed = 0;

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.magFilter)));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.minFilter)));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.mipFilter)));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.repeatU)));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.repeatV)));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.repeatW)));

    HashCombine(seed, std::hash<float>()(info.lodBias));

    HashCombine(seed, std::hash<bool>()(info.useAnisotropy));

    HashCombine(seed, std::hash<float>()(info.maxAnisotropy));

    HashCombine(seed, std::hash<bool>()(info.enableCompare));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.compareOp)));

    HashCombine(seed, std::hash<float>()(info.minLod));

    HashCombine(seed, std::hash<float>()(info.maxLod));

    HashCombine(seed, std::hash<int>()(static_cast<int>(info.borderColor)));

    HashCombine(seed, std::hash<bool>()(info.unnormalizedUVW));

    return seed;
}
} // namespace zen::rc
