#pragma once

#include "ZenRender/RDG/RenderGraph.h"
#include "ZenRender/RDG/RDGAsyncCompute.h"
#include "ZenRender/RDG/Detail/RenderSubmissionHistory.h"
#include "ZenRender/Pipeline/PipelineWarmup.h"
#include "ZenFoundation/Utils/UniquePtr.h"
#include <mutex>

namespace zen::rc
{
class PipelineCache;

// Optional integration for hosts that manage frame slots. The slot must be stable until
// its ticket resolves and the host reclaims it after all required serials complete.
struct RDGFrameRetirement
{
    ResourceRetirement       retirement;
    RHISubmissionTicket      submission;
    HeapVector<RHIResource*> resourcesPendingRelease;
};

struct RDGContextOptions
{
    bool                        asyncCompute{true};
    RenderGraph::ShaderResolver resolveShader{nullptr};
    // The host owns the swapchains. Registered hooks run only on the render owner.
    std::function<bool(const RHIResource*)> viewportResource;
    std::function<bool(const RHIViewport*)> recreationPending;
    std::function<void(RHIViewport*)>       requestRecreation;
};

struct RDGSubmitOptions
{
    // When false a threaded executor may return before native submission.
    bool              waitForSubmission{false};
    RDGDebugSnapshot* capture{nullptr};
    // Optional host upload flush. The plan is refreshed if it changes tracked state.
    std::function<bool()> beforeRecord;
};

enum class RDGSubmissionStatus : uint8_t
{
    eInvalid,
    eDeclined,
    eQueued,
    eAccepted,
    eBlocked
};

// Owned result. Wait resolves CPU handoff, and never implies GPU completion.
class RDGSubmission
{
public:
    bool IsSubmitted() const
    {
        return m_status == RDGSubmissionStatus::eQueued || m_status == RDGSubmissionStatus::eAccepted;
    }
    bool IsQueued() const
    {
        return m_ticket.IsValid();
    }
    // Copy to retain the CPU handoff past this result. Poll the context before consuming extractions.
    const RHISubmissionTicket& Ticket() const
    {
        return m_ticket;
    }
    RDGSubmissionStatus GetStatus() const
    {
        return m_status;
    }
    const RHIBatchResult& Wait() const
    {
        return IsQueued() ? m_ticket.Wait() : m_native;
    }
    ResourceRetirement Retirement() const;

private:
    friend class RDGContext;
    RDGSubmissionStatus m_status{RDGSubmissionStatus::eInvalid};
    RHIBatchResult      m_native;
    RHISubmissionTicket m_ticket;
    RHIDeviceRuntimePtr m_runtime;
};

// One render-owner context per executor. The host keeps the executor alive until
// shutdown and releases all graphs and extracted owners before destroying this context.
class RDGContext final : private RHIDestructionListener
{
public:
    explicit RDGContext(RHICommandListExecutor& executor, RDGContextOptions options = {});
    ~RDGContext();
    RDGContext(const RDGContext&)            = delete;
    RDGContext& operator=(const RDGContext&) = delete;

    bool IsValid() const
    {
        return m_registered;
    }
    bool OwnsResource(const RHIResource& resource) const
    {
        return IsValid() && resource.GetRuntime() == &m_pRHIExecutor->GetRuntime();
    }
    bool AreSubmissionsBlocked() const
    {
        return !m_registered || m_submissionBlocked || m_pRHIExecutor->AreSubmissionsBlocked();
    }
    RDGSubmission      Submit(RenderGraph& graph, RHIViewport* viewport = nullptr, const RDGSubmitOptions& options = {});
    bool               Prepare(RenderGraph& graph, PipelineBatch* batch = nullptr);
    bool               Poll(bool wait = false);
    bool               WaitForCompletion(const RDGSubmission& result);
    void               SetFrameNumber(uint64_t frame, RDGFrameRetirement* slot = nullptr);
    void               SetAsyncCompute(bool enabled);
    AsyncComputeStatus GetAsyncComputeStatus() const
    {
        return m_asyncComputeStatus;
    }
    uint64_t GetFrameNumber() const
    {
        return m_frameNumber;
    }
    const RHIQueueCapabilities& GetQueueCapabilities() const
    {
        return m_queueCapabilities;
    }
    ResourceRetirement CaptureResourceRetirement() const;
    bool               IsResourceRetired(const ResourceRetirement& requirement) const;
    void               InvalidateExternalState(const RHIResource* resource);
    void               InvalidatePipelines(RenderGraph* graph = nullptr);
    // Retire only this shader generation after the host stops recording its variants.
    void        InvalidateShaderPipelines(const RHIShader& shader);
    RDGMetrics& GetMetrics()
    {
        return m_rdgExecutor.GetMetrics();
    }
    RHIRenderingLayout* AcquireRenderingLayout();
    void                ReleaseRenderingLayout(RHIRenderingLayout* layout);
    void                DeferReleaseResource(RHIResource* resource);
    RHIPipeline*        GetOrCreateGfxPipeline(const RHIGfxPipelineStates&                            states,
                                               RHIShader*                                             shader,
                                               const RHIRenderingLayout*                              layout,
                                               const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {});
    RHIPipeline*        GetOrCreateComputePipeline(RHIShader* shader);
    RHIPipeline*        GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info);
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    // Render owner only. Poll or invalidate pending requests to release their slots.
    // A live request for the same recipe joins its CPU job and reuses a successful result.
    PipelinePreparationResult TryPreparePipeline(const RHIComputePipelineCreateInfo& info);
    PipelinePreparationResult TryPreparePipeline(const RHIRayTracingPipelineCreateInfo& info);
    PipelinePreparationResult TryPreparePipeline(const RHIGfxPipelineCreateInfo&                        info,
                                                 const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {});
#endif
    const PipelineCacheMetrics& GetPipelineCacheMetrics() const;
    void                        SetPipelineWarmupCollection(bool enabled, uint64_t configuration = 0);
    PipelineWarmupStatus        ExportPipelineWarmup(HeapVector<uint8_t>& bytes) const;
    PipelineWarmupResult        ImportPipelineWarmup(std::span<const uint8_t>    bytes,
                                                     std::span<RHIShader* const> shaders,
                                                     uint64_t                    configuration = 0,
                                                     PipelineBatch*              batch         = nullptr);

private:
    struct PendingSubmission;
    friend class RenderGraph;
    friend class RDGExecutor;
    friend class PipelineBatch;
    friend class RDGPassCompiler;
    friend class RDGResourceManager;
    friend struct RDGSubmissionTestAccess;
    friend struct RDGExecutionPlanTestAccess;
    RHICommandListExecutor& GetRHI() const
    {
        return *m_pRHIExecutor;
    }
    bool                       TimePipelineRequests() const;
    bool                       IsViewportResource(const RHIResource* resource) const;
    bool                       IsViewportRecreationPending(const RHIViewport* viewport) const;
    void                       RequestRecreation(RHIViewport* viewport);
    RDGAsyncComputeEligibility ResolveAsyncComputeEligibility(const RenderGraph& graph, const RDGPassNode& node) const;
    bool Record(RDGExecutor::ExecutionPlan& plan, RHIViewport* viewport, PendingSubmission* pending, RHIBatchResult& native);
    RHICommandList* AcquireList(RHICommandContextType queue);
    void            ReleaseList(RHICommandList* list);
    void            AcquireScheduledCmdLists(const RDGSchedule& schedule, HeapVector<RHICommandList*>& lists);
    void            ReleaseScheduledCmdLists(VectorView<RHICommandList*> lists);
    void            StampFrame();
    struct PendingSubmission
    {
        RHISubmissionTicket               ticket;
        RDGFrameRetirement*               frame{nullptr};
        RHIViewport*                      viewport{nullptr};
        HeapVector<RDGDeferredExtraction> extractions;
        NameID                            graphName;
        uint32_t                          computePassCount{0};
    };

    RHISubmissionResult SubmitRecordedGraph(RenderGraph&       graph,
                                            RHICommandList&    commands,
                                            RHIViewport*       viewport,
                                            PendingSubmission* pending,
                                            RHIBatchResult&    native);

    bool ExecuteScheduledGraph(RDGExecutor::ExecutionPlan& plan,
                               RHIViewport*                viewport,
                               PendingSubmission*          pending,
                               RHIBatchResult&             native);

    RHISubmissionResult SubmitRecordedGroups(RenderGraph&                graph,
                                             const RDGSchedule&          schedule,
                                             RenderSubmissionUpdate&     update,
                                             VectorView<RHICommandList*> lists,
                                             RHIViewport*                viewport,
                                             PendingSubmission*          pending,
                                             RHIBatchResult&             native);

    bool PrepareGraphSubmission(const RenderGraph& graph, RHICommandList& commands, RenderSubmissionUpdate& update);

    bool PrepareScheduledSubmissionHistory(const RenderGraph&      graph,
                                           const RDGSchedule&      schedule,
                                           RenderSubmissionUpdate& update,
                                           bool                    serializeReads = false);

    void LogTransferSubmission(const RenderGraph& graph, RHICommandContextType queue, uint64_t serial);

    void LogAsyncComputeSubmission(NameID graphName, uint32_t computePassCount, const RHIBatchResult& result);

    void CompleteSubmission(PendingSubmission& pending, const RHIBatchResult& result);

    void CollectDestroyedResourceHistory();

    // Runs where the release's cleanup runs (the RHI worker in threaded mode); CollectDestroyedResourceHistory applies
    // the IDs on the render thread.
    void OnResourceDestroyed(uint64_t stableId) override;


    RHICommandListExecutor*                                                m_pRHIExecutor;
    RDGContextOptions                                                      m_options;
    RHIQueueCapabilities                                                   m_queueCapabilities;
    AsyncComputeStatus                                                     m_asyncComputeStatus{};
    RDGExecutor                                                            m_rdgExecutor;
    UniquePtr<PipelineCache>                                               m_pipelines;
    RDGFrameRetirement*                                                    m_frame{nullptr};
    uint64_t                                                               m_frameNumber{0};
    RHIViewport*                                                           m_presenting{nullptr};
    HeapVector<PendingSubmission>                                          m_pendingSubmissions;
    RenderSubmissionHistory                                                m_submissionHistory;
    HeapVector<uint64_t>                                                   m_destroyedResourceIds;
    std::mutex                                                             m_pendingDestroyedMutex;
    HeapVector<uint64_t>                                                   m_pendingDestroyedResourceIds;
    HeapVector<RHIRenderingLayout*>                                        m_renderingLayoutPool;
    std::array<HeapVector<RHICommandList*>, RHICompletionSet::kQueueCount> m_lists;
    bool                                                                   m_submissionBlocked{false};
    bool                                                                   m_registered{false};
    bool                                                                   m_loggedTransferSubmission{false};
    bool                                                                   m_loggedGraphicsTransferSubmission{false};
    bool                                                                   m_loggedAsyncComputeSubmission{false};
};
} // namespace zen::rc
