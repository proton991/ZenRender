#pragma once
#include "ZenRender/Runtime/RenderFrameState.h"
#include "ZenRender/Runtime/ShaderProgram.h"
#include "ZenRender/Runtime/StagingUploadQueue.h"
#include "ZenRender/Renderer/Renderer.h"
#include "ZenRender/RDG/RDGFormats.h"
#include "ZenFoundation/Templates/HashMap.h"
#include "ZenFoundation/Utils/UniquePtr.h"
#include "ZenRHI/RHICommandListExecutor.h"

namespace zen::rc
{
class RendererServer;
class PipelineBatch;

// The caller owns these bindings through DispatchFrame. A null renderer submits
// an empty frame, preserving the histories of a temporarily hidden view.
struct FrameRequest
{
    Renderer*                    renderer{nullptr};
    uint64_t                     view{0};
    std::span<const RenderInput> inputs;
    RHIViewport*                 presentation{nullptr};
    RDGDebugSnapshot*            capture{nullptr};
    bool                         precache{false};
    bool                         sceneDispatch{false}; // RDG metrics classification.
    PipelineBatch*               pipelines{};
};

// ZEN_VERIFY* entry checks enforce programmer preconditions and abort in Release too.
// Validate asset/user input before calling: initialization, resource identity, buffer sizes
// (including alignment padding), upload ranges and texture-view ranges are caller contracts.
// Null/false/status results describe supported allocation/submission failures; they do not
// make unchecked content valid. Keep content rejection in the loader or renderer boundary.
// Render-owner thread only. Owns the executor, frame slots and viewports created through it.
// Initialize once, after optional viewport creation. Destroy renderers before their device.
class RenderDevice
{
public:
    // Relative module paths resolve under shaderDirectory. An optional host resolver
    // overrides named graph lookup for applications that supply their own shader cache.
    explicit RenderDevice(UniquePtr<RHICommandListExecutor>&& executor,
                          bool                                asyncCompute    = true,
                          std::filesystem::path               shaderDirectory = {},
                          RenderGraph::ShaderResolver         resolveShader   = {});
    RenderDevice(UniquePtr<RHICommandListExecutor>&& executor, bool asyncCompute, RenderGraph::ShaderResolver resolveShader);
    virtual ~RenderDevice();
    RenderDevice(const RenderDevice&)            = delete;
    RenderDevice& operator=(const RenderDevice&) = delete;

    void         Init(RHIViewport* mainViewport = nullptr);
    virtual void Destroy();

    ShaderProgramManager& GetShaderProgramManager()
    {
        return m_shaderPrograms;
    }

    const ShaderProgramManager& GetShaderProgramManager() const
    {
        return m_shaderPrograms;
    }

    // Snapshot of the render owner timeline. The RHI worker may still be processing an earlier frame.
    RenderFrameState GetFrameState() const
    {
        return m_frameState;
    }

    RHIViewport* GetMainViewport() const
    {
        return m_pMainViewport;
    }

    // A null viewport submits offscreen and waits for native acceptance. Threaded
    // presentation can return on handoff. PollFrameSubmissions confirms acceptance.
    RenderFrameResult ExecuteRenderGraph(RHIViewport* pViewport, RDGDebugSnapshot* capture = nullptr);

    // Poll ready submissions and recreate pending swapchains before scene update and graph
    // declaration. A presentation viewport without backbuffers joins the pending viewports.
    void PrepareFrame(RHIViewport* presentation = nullptr);

    // PrepareFrame first, then bind the current attachments. DispatchFrame registers
    // the view and owns Begin/Build/End and submission. The caller handles temporal
    // outcomes as for Renderer::Build and advances exactly once with NextFrame.
    // A successful precache discards the build and reports eDeclined.
    RenderFrameResult DispatchFrame(const FrameRequest& request);

    bool PrecacheFrameGraph(PipelineBatch* batch = nullptr);

    bool PollFrameSubmissions(bool wait = false);

    void FlushRHIThread();

    RHIThreadMetrics GetRHIThreadMetrics() const;

    // Render-thread cumulative observations. Poll duration includes confirmation/retirement work.
    uint64_t GetFrameSubmissionWaitNS() const
    {
        return m_frameSubmissionWaitNS;
    }

    uint64_t GetStagedUploadBytes() const
    {
        return m_pUploadQueue != nullptr ? m_pUploadQueue->GetStagedBytes() : 0;
    }

    StagingPoolStatistics GetStagingPoolStatistics() const
    {
        return m_stagingBufferManager.GetStatistics();
    }

    void ResetStagingPoolStatistics()
    {
        m_stagingBufferManager.ResetStatistics();
    }

    const RHIQueueCapabilities& GetQueueCapabilities() const
    {
        return m_context->GetQueueCapabilities();
    }

    AsyncComputeStatus GetAsyncComputeStatus() const
    {
        return m_context->GetAsyncComputeStatus();
    }

    bool IsAsyncComputeEnabled() const
    {
        return m_asyncCompute;
    }

    bool SetAsyncCompute(bool enabled);

    bool CanReconfigureResources() const;

    // Drain submissions and release the previous frame graph's borrowed resources.
    bool PrepareForResourceReconfiguration();

    // Drain submissions and immediately free all pooled transient frame-graph allocations.
    bool ReleaseFrameGraphPool();

    // A retirement output permits queued standalone handoff on threaded, timeline-capable backends.
    // Without it, standalone execution waits for native acceptance as before.
    bool ExecuteRenderGraph(RenderGraph& rdg, ResourceRetirement* retirement = nullptr);

    // The caller owns the initial resource reference; no persistent device owner.
    RHIBuffer* CreateBuffer(const RHIBufferCreateInfo& info);

    uint64_t GetBufferAllocationSize(const RHIBufferCreateInfo& info);

    RHITexture* CreateTexture(const RHITextureCreateInfo& info);

    RHICompletionSet GetSubmittedSerials() const;

    // Published completion only; collection and frame boundaries request progress polling.
    RHICompletionSet GetCachedCompletedSerials() const;

    ResourceRetirement CaptureResourceRetirement();

    bool IsResourceRetired(const ResourceRetirement& requirement) const;

    // Borrow the executor until Destroy. RenderDevice owns its frame boundaries and shutdown.
    const DynamicRHI& GetRHI() const
    {
        return *m_pRHIExecutor;
    }

    RHICommandListExecutor& GetRHI()
    {
        return *m_pRHIExecutor;
    }

    uint64_t GetFrameNumber() const
    {
        return ToValue(GetFrameState().GetFrameNumber());
    }

    bool AreSubmissionsBlocked() const
    {
        return m_submissionBlocked || (m_context && m_context->AreSubmissionsBlocked());
    }

    void InvalidateRDGPassCompilerForResize();

    RenderGraph* GetCurrentFrameRDG() const
    {
        return m_frameRDG.Get();
    }

    void InvalidateExternalTextureState(RHITexture* pTexture);

    void InvalidateExternalBufferState(RHIBuffer* pBuffer);

    RHITexture* CreateTextureColorRT(const TextureFormat& texFormat, TextureUsageHint usageHint, NameID texName);

    RHITexture* CreateTextureDepthStencilRT(const TextureFormat& texFormat, TextureUsageHint usageHint, NameID texName);

    RHITexture* CreateTextureStorage(const TextureFormat& texFormat, TextureUsageHint usageHint, NameID texName);

    RHITexture* CreateTextureSampled(const TextureFormat& texFormat, TextureUsageHint usageHint, NameID texName);

    RHITexture* CreateTextureDummy(const TextureFormat& texFormat, TextureUsageHint usageHint, NameID texName);

    // Requires a non-null texture and nonempty layer/mip ranges inside its allocation.
    RHITextureView* CreateTextureView(RHITexture* pTexture, const TextureViewFormat& viewFormat, NameID texViewName);

    void DestroyTexture(RHITexture* pTexture);

    // Copies the payload into the staging queue; graph execution submits it.
    void UpdateTexture(RHITexture*                            texture,
                       VectorView<RHIBufferTextureCopyRegion> regions,
                       uint32_t                               dataSize,
                       const uint8_t*                         data);

    RHIBuffer* CreateVertexBuffer(uint32_t dataSize, const uint8_t* pData);

    RHIBuffer* CreateIndexBuffer(uint32_t dataSize, const uint8_t* pData);

    RHIBuffer* CreateUniformBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName);

    RHIBuffer* CreateStorageBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName);

    RHIBuffer* CreateIndirectBuffer(uint32_t dataSize, const uint8_t* pData, NameID bufferName);

    bool UpdateBuffer(RHIBuffer* pBufferHandle, uint32_t dataSize, const uint8_t* pData, uint32_t offset = 0);

    void DestroyBuffer(RHIBuffer* pBufferHandle);

    bool ResolveStagingFlushAction(StagingFlushAction action, StagingBufferManager* manager = nullptr);

    RHIPipeline* GetOrCreateGfxPipeline(const RHIGfxPipelineStates&                            PSO,
                                        RHIShader*                                             pShader,
                                        const RHIRenderingLayout*                              pRenderingLayout,
                                        const HashMap<uint32_t, RHIShaderSpecializationValue>& specializationConstants);

    RHIPipeline* GetOrCreateComputePipeline(RHIShader* pShader);

    RHIPipeline* GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info);

    const PipelineCacheMetrics& GetPipelineCacheMetrics() const
    {
        return m_context->GetPipelineCacheMetrics();
    }

    RDGContext& GetRDGContext() const
    {
        return *m_context;
    }

    RDGMetrics& GetRDGMetrics()
    {
        return m_context->GetMetrics();
    }

    // Retire one already-owned reference after submitted work on both queues completes.
    void DeferReleaseResource(RHIResource* resource);

    // Nonblocking retirement sweep, also usable when no new frame is being started.
    void CollectCompletedResources();

    RHIViewport* CreateViewport(zen::RHIWindowHandle pWindow, uint32_t width, uint32_t height, bool enableVSync = true);

    void DestroyViewport(RHIViewport* pViewport);

    void ResizeViewport(RHIViewport* pViewport, uint32_t width, uint32_t height);

    RHISampler* CreateSampler(const RHISamplerCreateInfo& samplerInfo);

    void ProcessViewportResize(uint32_t width, uint32_t height);

    void WaitForPreviousFrames();

    void NextFrame();

    void WaitForIdle() const
    {
        m_pRHIExecutor->WaitDeviceIdle();
    }

    const RHIGPUInfo& GetGPUInfo() const
    {
        return m_pRHIExecutor->QueryGPUInfo();
    }

    RHIGPUMemoryStats GetGPUMemoryStats() const
    {
        return m_pRHIExecutor->GetGPUMemoryStats();
    }

    // Borrowed between the server's construction and destruction on the render owner.
    RendererServer* GetRendererServer() const
    {
        return m_pRendererServer;
    }

    bool PrepareForSceneReplacement();

    StagingUploadQueue* GetUploadQueue() const
    {
        return m_pUploadQueue;
    }

private:
    friend class RendererServer;
    RendererServer* m_pRendererServer{nullptr};

    bool HasExecutor() const
    {
        return m_pRHIExecutor.Get() != nullptr;
    }

    void ProcessDeferredViewportResize();

    bool IsViewportRecreationPending(const RHIViewport* viewport) const;

    void SetViewportRecreationPending(RHIViewport* viewport, bool pending);

    uint32_t GetCurrentFrameSlot() const
    {
        return ToIndex(GetFrameState().GetFrameSlot());
    }

    void BeginFrame();

    void EndFrame();

    void ProcessPendingFreeResources(RenderFrameSlot frameSlot, bool ignoreCompletionGate = false);

    // Waits for the GPU work and retirement of the frame that last used this slot.
    bool WaitForFrameSlot(RenderFrameSlot frameSlot);

    bool ConfigureFrameGraphPool(uint32_t framesInFlight);

    void StampOutgoingFrameSerials();

    bool IsViewportResource(const RHIResource* resource) const;

    RHIBuffer* CreateInitializedBuffer(const RHIBufferCreateInfo& info, uint32_t dataSize, const uint8_t* data, bool padData);

    bool InitializeBufferData(RHIBuffer* buffer, uint32_t dataSize, const uint8_t* data);

    bool UpdateBufferInternal(RHIBuffer* pBufferHandle, uint32_t offset, uint32_t dataSize, const uint8_t* pData);

    friend struct RDGSubmissionTestAccess;
    friend struct RDGExecutionPlanTestAccess;

    static size_t CalcSamplerHash(const RHISamplerCreateInfo& info);

    size_t PadUniformBufferSize(size_t originalSize);

    size_t PadStorageBufferSize(size_t originalSize);

    UniquePtr<RHICommandListExecutor> m_pRHIExecutor;
    const uint32_t                    m_numFrames;
    RenderFrameState                  m_frameState;
    bool                              m_asyncCompute;
    UniquePtr<RDGContext>             m_context;
    ShaderProgramManager              m_shaderPrograms;
    // Each viewport waits on its own surface; the others keep presenting.
    HeapVector<RHIViewport*> m_recreateViewports;

#if defined(ZEN_DEBUG)
    uint32_t m_forceRecreationInterval{0};
    uint32_t m_framesSinceRecreation{0};
#endif

    struct FrameSlot : RDGFrameRetirement
    {
        HeapVector<RHIBuffer*>  buffersPendingFree;
        HeapVector<RHITexture*> texturesPendingFree;
    };
    HeapVector<FrameSlot> m_frames;

    StagingBufferManager m_stagingBufferManager;

    StagingUploadQueue* m_pUploadQueue{nullptr};

    uint64_t               m_frameSubmissionWaitNS{0};
    UniquePtr<RenderGraph> m_frameRDG;

    HashMap<size_t, RHISampler*> m_samplerCache;

    HeapVector<RHIBuffer*> m_buffers;

    HeapVector<RHIViewport*> m_viewports;
    RHIViewport*             m_pMainViewport{nullptr};

    bool m_resolvingStagingFlush{false};
    bool m_frameActive{false};
    bool m_frameWaitFailed{false};
    bool m_submissionBlocked{false};
    // Set on the first device-memory pressure; frames then keep one fewer frame in flight.
    bool m_memoryLimitedFrames{false};
};
} // namespace zen::rc
