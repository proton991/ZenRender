#include "ZenRender/RDG/RDGContext.h"
#include "ZenRender/RDG/Detail/RDGPassCompiler.h"
#include "Pipeline/PipelineCache.h"
#include "ZenFoundation/Utils/Errors.h"
#include "ZenRHI/RHICommandList.h"
#include <algorithm>
#include <utility>

namespace zen::rc
{
RenderGraph::RenderGraph(RDGContext& context, NameID tag) :
    m_rdgTag(tag),
    m_rhi(context.IsValid() ? &context.GetRHI() : nullptr),
    m_resolveShader(context.m_options.resolveShader),
    m_poolAlloc(64 * 1024)
{
    m_resourceManager.SetFrameArena(&m_poolAlloc);
    m_resourceManager.SetOwner(this);
}

ResourceRetirement RDGSubmission::Retirement() const
{
    ResourceRetirement retirement;
    if (IsQueued())
    {
        retirement.pending.push_back(m_ticket);
    }
    else
    {
        retirement.requiredSerials = m_native.requiredSerials;
    }
    return retirement;
}

RDGContext::RDGContext(RHICommandListExecutor& executor, RDGContextOptions options) :
    m_pRHIExecutor(&executor),
    m_options(std::move(options)),
    m_queueCapabilities(executor.GetQueueCapabilities()),
    m_rdgExecutor(this)
{
    SetAsyncCompute(m_options.asyncCompute);
    RHIDestructionListener* expected = nullptr;
    m_registered                     = executor.GetRuntime().destructionListener.compare_exchange_strong(expected, this);
    if (m_registered)
    {
        m_pipelines = MakeUnique<PipelineCache>(executor, [this](RHIPipeline* pipeline) { DeferReleaseResource(pipeline); });
    }
    else
    {
        ZEN_LOG_ERROR("The RHI device already has a destruction listener");
    }
}

RDGContext::~RDGContext()
{
    if (m_registered)
    {
        // The host has stopped all release producers. Drain queued cleanup before detaching
        // the listener. Outstanding native uses are still protected by the executor.
        Poll(true);
        m_frame = nullptr;
        m_pipelines->Invalidate();
        m_pipelines.Reset();
        for (RHIRenderingLayout* layout : m_renderingLayoutPool)
        {
            ZEN_DELETE(layout);
        }
        for (HeapVector<RHICommandList*>& pool : m_lists)
        {
            for (RHICommandList* list : pool)
            {
                ZEN_DELETE(list);
            }
        }
        m_pRHIExecutor->FlushRHIThread();
        CollectDestroyedResourceHistory();
        RHIDestructionListener* expected = this;
        m_pRHIExecutor->GetRuntime().destructionListener.compare_exchange_strong(expected, nullptr);
    }
}

void RDGContext::SetFrameNumber(uint64_t frame, RDGFrameRetirement* slot)
{
    m_frameNumber = frame;
    m_frame       = slot;
    if (m_pipelines)
    {
        m_pipelines->SetFrameNumber(frame);
    }
}

void RDGContext::SetAsyncCompute(bool enabled)
{
    m_asyncComputeStatus           = ResolveAsyncComputeStatus(enabled, m_queueCapabilities);
    m_loggedAsyncComputeSubmission = false;
}

bool RDGContext::Prepare(RenderGraph& graph, PipelineBatch* batch)
{
    // A collection pass is discarded by PrecacheFrameGraph. It never transitions
    // to compiled and cannot be submitted with unresolved pipelines.
    return !AreSubmissionsBlocked()
        && (batch ? m_rdgExecutor.CompileGraphInternal(&graph, batch) : m_rdgExecutor.Prepare(&graph));
}

RDGSubmission RDGContext::Submit(RenderGraph& graph, RHIViewport* viewport, const RDGSubmitOptions& options)
{
    RDGSubmission result;
    result.m_runtime = RHIDeviceRuntimePtr(&m_pRHIExecutor->GetRuntime());
    Poll();
    if (AreSubmissionsBlocked())
    {
        graph.Fail(RDGErrorCode::eSubmission, "GPU submission is blocked");
    }
    else if (IsViewportRecreationPending(viewport))
    {
        result.m_status = RDGSubmissionStatus::eDeclined;
    }
    else if (graph.Check(graph.m_rhi == m_pRHIExecutor, RDGErrorCode::eLifecycle, "Graph belongs to another context")
             && graph.Check(!m_rdgExecutor.m_executing, RDGErrorCode::eLifecycle, "Recursive graph submission"))
    {
        RDGExecutor::ExecutionPlan plan;
        RHIViewport*               previous = std::exchange(m_presenting, viewport);
        graph.m_debugCapture                = options.capture;
        if ((viewport == nullptr || graph.RequirePresentationState(viewport->GetColorBackBuffer()))
            && m_rdgExecutor.PrepareExecution(&graph, plan)
            && graph.Check(!options.beforeRecord || options.beforeRecord(), RDGErrorCode::eSubmission,
                           "Pending uploads failed before graph execution")
            && m_rdgExecutor.RefreshExecution(plan))
        {
            PendingSubmission pending;
            pending.frame    = viewport ? m_frame : nullptr;
            pending.viewport = viewport;
            const bool queue = !options.waitForSubmission && m_pRHIExecutor->GetRuntime().thread.IsThreaded()
                            && (viewport || m_queueCapabilities.asyncSubmissionDependencies);
            if (Record(plan, viewport, queue ? &pending : nullptr, result.m_native))
            {
                result.m_status = queue ? RDGSubmissionStatus::eQueued : RDGSubmissionStatus::eAccepted;
                if (viewport)
                {
                    m_rdgExecutor.GetResourceStateTracker().UpdateTextureState(
                        viewport->GetColorBackBuffer(), RHIAccessMode::eReadWrite, RHITextureUsage::eColorAttachment,
                        RHIFlags<RHIPipelineStageFlagBits>(RHIPipelineStageFlagBits::eColorAttachmentOutput));
                }
            }
            else if (graph.GetResult().code == RDGErrorCode::eSubmissionRejected)
            {
                result.m_status = RDGSubmissionStatus::eDeclined;
            }
            // Handoff owns the work even if the history commit failed.
            if (pending.ticket.IsValid())
            {
                result.m_ticket = pending.ticket;
                if (pending.frame != nullptr)
                {
                    pending.frame->submission = pending.ticket;
                }
                m_pendingSubmissions.push_back(std::move(pending));
                if (viewport == nullptr)
                {
                    StampFrame();
                }
            }
        }
        graph.m_debugCapture = nullptr;
        m_presenting         = previous;
    }
    if (AreSubmissionsBlocked())
    {
        result.m_status = RDGSubmissionStatus::eBlocked;
    }
    CollectDestroyedResourceHistory();
    return result;
}

bool RDGContext::Record(RDGExecutor::ExecutionPlan& plan,
                        RHIViewport*                viewport,
                        PendingSubmission*          pending,
                        RHIBatchResult&             native)
{
    bool recorded = false;
    if (m_asyncComputeStatus == AsyncComputeStatus::eAvailable)
    {
        recorded = ExecuteScheduledGraph(plan, viewport, pending, native);
    }
    else
    {
        RHICommandList* list =
            AcquireList(plan.transfer && !viewport ? RHICommandContextType::eTransfer : RHICommandContextType::eGraphics);
        if (plan.graph->Check(list != nullptr, RDGErrorCode::eAllocation, "Unable to acquire a command list"))
        {
            recorded =
                m_rdgExecutor.ExecutePrepared(plan, list,
                                              std::bind_front(&RDGContext::SubmitRecordedGraph, this, std::ref(*plan.graph),
                                                              std::ref(*list), viewport, pending, std::ref(native)),
                                              pending != nullptr);
            ReleaseList(list);
        }
    }
    return recorded;
}

bool RDGContext::WaitForCompletion(const RDGSubmission& result)
{
    bool complete = result.IsSubmitted() && result.m_runtime.Get() == &m_pRHIExecutor->GetRuntime();
    if (complete)
    {
        const RHIBatchResult& batch = result.Wait();
        complete                    = Poll() && batch.submission == RHISubmissionResult::eSuccess;
        for (size_t i = 0; complete && i < RHICompletionSet::kQueueCount; ++i)
        {
            const RHICommandContextType queue  = static_cast<RHICommandContextType>(i);
            const uint64_t              serial = batch.requiredSerials.Get(queue);
            complete                           = !serial || m_pRHIExecutor->WaitForCompletion(queue, serial);
        }
    }
    return complete;
}

bool RDGContext::IsViewportResource(const RHIResource* resource) const
{
    return resource
        && ((m_presenting
             && (resource == m_presenting->GetColorBackBuffer() || resource == m_presenting->GetDepthStencilBackBuffer()))
            || (m_options.viewportResource && m_options.viewportResource(resource)));
}

bool RDGContext::IsViewportRecreationPending(const RHIViewport* viewport) const
{
    return viewport && m_options.recreationPending && m_options.recreationPending(viewport);
}

void RDGContext::RequestRecreation(RHIViewport* viewport)
{
    if (viewport && m_options.requestRecreation)
    {
        m_options.requestRecreation(viewport);
    }
}

RHICommandList* RDGContext::AcquireList(RHICommandContextType queue)
{
    RHICommandList* list = nullptr;
    if (size_t(queue) < m_lists.size())
    {
        HeapVector<RHICommandList*>& pool = m_lists[size_t(queue)];
        if (pool.empty())
        {
            list = RHICommandList::Create(m_pRHIExecutor->GetCommandContext(queue));
        }
        else
        {
            list = pool.back();
            pool.pop_back();
        }
    }
    return list;
}

void RDGContext::ReleaseList(RHICommandList* list)
{
    if (list)
    {
        list->Reset();
        m_lists[size_t(list->GetContext()->GetContextType())].push_back(list);
    }
}

void RDGContext::AcquireScheduledCmdLists(const RDGSchedule& schedule, HeapVector<RHICommandList*>& lists)
{
    lists.reserve(schedule.groups.size());
    for (const RDGSubmissionGroup& group : schedule.groups)
    {
        lists.push_back(AcquireList(group.queue));
    }
}

void RDGContext::ReleaseScheduledCmdLists(VectorView<RHICommandList*> lists)
{
    for (RHICommandList* list : lists)
    {
        ReleaseList(list);
    }
}

void RDGContext::StampFrame()
{
    if (m_frame)
    {
        m_frame->retirement.Extend(CaptureResourceRetirement());
    }
}

void RDGContext::DeferReleaseResource(RHIResource* resource)
{
    if (resource)
    {
        if (m_frame)
        {
            m_frame->resourcesPendingRelease.push_back(resource);
            StampFrame();
        }
        else
        {
            m_pRHIExecutor->ReleaseWhenComplete(RHIResourcePtr<RHIResource>::Adopt(resource));
        }
    }
}

void RDGContext::InvalidateExternalState(const RHIResource* resource)
{
    if (resource != nullptr)
    {
        m_submissionHistory.Erase(resource->GetStableId());
        m_rdgExecutor.GetResourceStateTracker().RemoveResourceState(resource->GetStableId(), true);
    }
}

void RDGContext::InvalidatePipelines(RenderGraph* graph)
{
    if (m_pipelines && (!graph || graph->m_rhi == m_pRHIExecutor))
    {
        if (graph && graph->Reset())
        {
            graph->TrimCompiledPassStorage();
            graph->GetResourceManager()->TrimPool(true);
        }
        m_pipelines->Invalidate();
    }
}

void RDGContext::InvalidateShaderPipelines(const RHIShader& shader)
{
    if (m_pipelines)
    {
        m_pipelines->Invalidate(&shader);
    }
}

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
PipelinePreparationResult RDGContext::TryPreparePipeline(const RHIComputePipelineCreateInfo& info)
{
    return m_pipelines ? m_pipelines->TryPreparePipeline(*m_pRHIExecutor, info) : PipelinePreparationResult{};
}

PipelinePreparationResult RDGContext::TryPreparePipeline(const RHIRayTracingPipelineCreateInfo& info)
{
    return m_pipelines ? m_pipelines->TryPreparePipeline(*m_pRHIExecutor, info) : PipelinePreparationResult{};
}

PipelinePreparationResult RDGContext::TryPreparePipeline(const RHIGfxPipelineCreateInfo&                        info,
                                                         const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    return m_pipelines ? m_pipelines->TryPreparePipeline(*m_pRHIExecutor, info, constants) : PipelinePreparationResult{};
}
#endif

bool RDGContext::TimePipelineRequests() const
{
    const RDGMetricsOptions& options = m_rdgExecutor.GetMetrics().GetOptions();
    return options.logging.enabled && options.preparationTimings;
}

RHIPipeline* RDGContext::GetOrCreateGfxPipeline(const RHIGfxPipelineStates&                            states,
                                                RHIShader*                                             shader,
                                                const RHIRenderingLayout*                              layout,
                                                const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    return m_pipelines ? m_pipelines->GetOrCreateGfxPipeline(states, shader, layout, constants, TimePipelineRequests())
                       : nullptr;
}

RHIPipeline* RDGContext::GetOrCreateComputePipeline(RHIShader* shader)
{
    return m_pipelines ? m_pipelines->GetOrCreateComputePipeline(shader, TimePipelineRequests()) : nullptr;
}

RHIPipeline* RDGContext::GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info)
{
    return m_pipelines ? m_pipelines->GetOrCreateRayTracingPipeline(info, TimePipelineRequests()) : nullptr;
}

const PipelineCacheMetrics& RDGContext::GetPipelineCacheMetrics() const
{
    static const PipelineCacheMetrics empty{};
    return m_pipelines ? m_pipelines->GetPipelineCacheMetrics() : empty;
}

void RDGContext::SetPipelineWarmupCollection(bool enabled, uint64_t configuration)
{
    if (m_pipelines)
    {
        m_pipelines->SetPipelineWarmupCollection(enabled, configuration);
    }
}

PipelineWarmupStatus RDGContext::ExportPipelineWarmup(HeapVector<uint8_t>& bytes) const
{
    return m_pipelines ? m_pipelines->ExportPipelineWarmup(bytes) : PipelineWarmupStatus::eNoData;
}

PipelineWarmupResult RDGContext::ImportPipelineWarmup(std::span<const uint8_t>    bytes,
                                                      std::span<RHIShader* const> shaders,
                                                      uint64_t                    configuration,
                                                      PipelineBatch*              batch)
{
    return m_pipelines ? m_pipelines->ImportPipelineWarmup(bytes, shaders, configuration, batch) : PipelineWarmupResult{};
}

void RDGContext::CompleteSubmission(PendingSubmission& pending, const RHIBatchResult& result)
{
    if (pending.frame != nullptr)
    {
        pending.frame->retirement.requiredSerials.Extend(result.requiredSerials);

        pending.frame->submission = {};
    }

    if (result.submission == RHISubmissionResult::eSuccess && !m_submissionBlocked && m_submissionHistory.ResolveAccepted())
    {
        LogAsyncComputeSubmission(pending.graphName, pending.computePassCount, result);

        for (const RDGDeferredExtraction& extraction : pending.extractions)
        {
            if (extraction.state->resource == nullptr)
            {
                extraction.resource->AddReference();

                extraction.state->resource = extraction.resource.Get();

                extraction.state->device   = this;
            }
        }

        if (result.needsRecreation)
        {
            RequestRecreation(pending.viewport);
        }
    }
    else
    {
        m_submissionBlocked                     = true;

        m_rdgExecutor.GetResourceStateTracker() = ResourceStateTracker();

        m_submissionHistory.Clear();

        if (!result.cause.IsFailure())
        {
            ZEN_LOG_ERROR("RHI submission history could not be confirmed; rendering stopped");
        }
    }
}

bool RDGContext::Poll(bool wait)
{
    while (!m_pendingSubmissions.empty() && (wait || m_pendingSubmissions[0].ticket.IsReady()))
    {
        PendingSubmission& pending   = m_pendingSubmissions[0];

        const RHIBatchResult& result = pending.ticket.Wait();

        CompleteSubmission(pending, result);

        m_pendingSubmissions.pop_front();
    }

    CollectDestroyedResourceHistory();

    return !AreSubmissionsBlocked();
}

void RDGContext::CollectDestroyedResourceHistory()
{
    // A submission callback can poll while ExecutePrepared still owns a private
    // tracker/metrics copy. Defer draining until that copy commits or rolls back.
    if (m_pRHIExecutor != nullptr && !m_rdgExecutor.m_executing)
    {
        {
            const std::lock_guard<std::mutex> lock(m_pendingDestroyedMutex);

            std::swap(m_destroyedResourceIds, m_pendingDestroyedResourceIds);
        }

        for (uint64_t resourceId : m_destroyedResourceIds)
        {
            m_submissionHistory.Erase(resourceId);

            m_rdgExecutor.GetResourceStateTracker().RemoveResourceState(resourceId);
        }

        m_destroyedResourceIds.clear();
    }
}

void RDGContext::OnResourceDestroyed(uint64_t stableId)
{
    const std::lock_guard<std::mutex> lock(m_pendingDestroyedMutex);

    m_pendingDestroyedResourceIds.push_back(stableId);
}

bool RDGContext::ExecuteScheduledGraph(RDGExecutor::ExecutionPlan& plan,
                                       RHIViewport*                viewport,
                                       PendingSubmission*          pending,
                                       RHIBatchResult&             native)
{
    RenderSubmissionUpdate update;

    bool result = PrepareScheduledSubmissionHistory(*plan.graph, plan.schedule, update);

    if (result)
    {
        plan.schedule = std::move(update.schedule);

        HeapVector<RHICommandList*> lists;

        AcquireScheduledCmdLists(plan.schedule, lists);

        result = plan.graph->Check(std::find(lists.begin(), lists.end(), nullptr) == lists.end(), RDGErrorCode::eAllocation,
                                   "Unable to acquire scheduled command lists")
              && m_rdgExecutor.ExecutePreparedGroups(
                  plan, lists, update.initialStates,
                  std::bind_front(&RDGContext::SubmitRecordedGroups, this, std::ref(*plan.graph), std::cref(plan.schedule),
                                  std::ref(update), VectorView<RHICommandList*>(lists), viewport, pending, std::ref(native)),
                  pending != nullptr);

        ReleaseScheduledCmdLists(lists);
    }

    return result;
}

RHISubmissionResult RDGContext::SubmitRecordedGroups(RenderGraph&                graph,
                                                     const RDGSchedule&          schedule,
                                                     RenderSubmissionUpdate&     update,
                                                     VectorView<RHICommandList*> lists,
                                                     RHIViewport*                viewport,
                                                     PendingSubmission*          pending,
                                                     RHIBatchResult&             native)
{
    Poll();

    RHISubmissionResult result = RHISubmissionResult::eRejected;

    bool valid = !AreSubmissionsBlocked() && !IsViewportRecreationPending(viewport) && m_submissionHistory.CanCommit(update)
              && lists.size() == schedule.groups.size();

    HeapVector<RHISubmissionGroup> submissions;

    uint32_t computePassCount = 0;

    for (size_t i = 0; valid && i < schedule.groups.size(); ++i)
    {
        const RDGSubmissionGroup& source = schedule.groups[i];

        if (source.queue == RHICommandContextType::eAsyncCompute)
        {
            computePassCount += uint32_t(source.passes.size());
        }

        RHISubmissionGroup& submission = submissions.emplace_back();

        submission.commands            = lists[i];

        for (uint32_t id : source.predecessors)
        {
            valid &= id < i;

            if (valid)
            {
                submission.predecessors.push_back({schedule.groups[id].queue, 0, update.state, id});
            }
        }

        for (uint32_t id : source.externalPredecessors)
        {
            valid &= id < update.externalPoints.size();

            if (valid)
            {
                submission.predecessors.push_back(update.externalPoints[id]);
            }
        }
    }

    if (valid && pending != nullptr)
    {
        pending->graphName        = graph.m_rdgTag;

        pending->computePassCount = computePassCount;

        graph.m_resourceManager.StageExtractions(pending->extractions);

        pending->ticket = pending->viewport != nullptr ? m_pRHIExecutor->SubmitFrame(submissions, viewport, update.state)
                                                       : m_pRHIExecutor->SubmitQueuedGroups(submissions, update.state);

        if (pending->ticket.IsValid())
        {
            result = m_submissionHistory.Commit(update) ? RHISubmissionResult::eSuccess : RHISubmissionResult::eFatal;
        }
    }
    else if (valid)
    {
        native = m_pRHIExecutor->SubmitGroups(submissions, update.state, viewport);

        StampFrame();
        result = native.submission;

        if (native.needsRecreation)
        {
            RequestRecreation(viewport);
        }

        if (result == RHISubmissionResult::eSuccess && !m_queueCapabilities.asyncSubmissionDependencies
            && !m_queueCapabilities.AreQueuesShared(RHICommandContextType::eTransfer, RHICommandContextType::eGraphics))
        {
            // Preserve synchronous upload completion on backends without timeline waits.
            for (const RHISubmissionGroupResult& group : native.groups)
            {
                if (result == RHISubmissionResult::eSuccess && group.accepted.queue == RHICommandContextType::eTransfer
                    && !m_pRHIExecutor->WaitForCompletion(group.accepted.queue, group.accepted.serial))
                {
                    result = RHISubmissionResult::eFatal;
                }
            }
        }

        if (result == RHISubmissionResult::eSuccess)
        {
            if (m_submissionHistory.Commit(update) && m_submissionHistory.ResolveAccepted())
            {
                LogAsyncComputeSubmission(graph.m_rdgTag, computePassCount, native);

                for (const RHISubmissionGroupResult& group : native.groups)
                {
                    if (group.accepted.serial != 0)
                    {
                        LogTransferSubmission(graph, group.accepted.queue, group.accepted.serial);
                    }
                }
            }
            else
            {
                result = RHISubmissionResult::eFatal;
            }
        }
    }

    if (AreSubmissionsBlocked() || result == RHISubmissionResult::eFatal)
    {
        m_submissionBlocked = true;

        m_submissionHistory.Clear();

        result = RHISubmissionResult::eFatal;
    }

    return result;
}

void RDGContext::LogAsyncComputeSubmission(NameID graphName, uint32_t computePassCount, const RHIBatchResult& result)
{
    if (!m_loggedAsyncComputeSubmission && computePassCount != 0 && result.submission == RHISubmissionResult::eSuccess)
    {
        uint64_t serial = 0;

        for (const RHISubmissionGroupResult& group : result.groups)
        {
            if (group.submission == RHISubmissionResult::eSuccess
                && group.accepted.queue == RHICommandContextType::eAsyncCompute)
            {
                serial = std::max(serial, group.accepted.serial);
            }
        }

        if (serial != 0)
        {
            ZEN_LOG_INFO("Async compute in use: graph={}; passes={}; compute serial={}", graphName.ToString(), computePassCount,
                         serial);

            m_loggedAsyncComputeSubmission = true;
        }
    }
}

bool RDGContext::PrepareScheduledSubmissionHistory(const RenderGraph&      graph,
                                                   const RDGSchedule&      schedule,
                                                   RenderSubmissionUpdate& update,
                                                   bool                    serializeReads)
{
    HeapVector<HeapVector<RenderSubmissionAccess>> accesses(schedule.groups.size());

    m_submissionBlocked |= !m_submissionHistory.ResolveAccepted();

    bool valid           = !AreSubmissionsBlocked();

    for (size_t groupIndex = 0; valid && groupIndex < schedule.groups.size(); ++groupIndex)
    {
        for (const RDGScheduledPass& pass : schedule.groups[groupIndex].passes)
        {
            valid                   = pass.nodeId.IsValid() && uint32_t(pass.nodeId) < graph.m_nodes.size();

            const RDGNodeBase* node = valid ? graph.GetNodeBaseById(pass.nodeId) : nullptr;

            for (uint32_t i = 0; valid && i < node->accessCount; ++i)
            {
                const RDGAccess& access                        = graph.m_accesses[node->accessOffset + i];

                const RDGResourceManager::Allocation* resource = graph.m_resourceManager.FindResourceByIdx(access.resourceId);

                const RHIResource* physical = resource == nullptr ? nullptr : resource->GetPhysicalResource();

                valid                       = physical != nullptr;

                if (valid)
                {
                    accesses[groupIndex].push_back({physical->GetStableId(), resource->type == RDGResourceType::eTexture,
                                                    physical->IsAsyncComputeAccessible(), access});
                }
            }

            if (!valid)
            {
                break;
            }
        }
    }

    valid = valid && m_submissionHistory.Prepare(schedule, accesses, m_queueCapabilities, update, serializeReads);

    return valid;
}

bool RDGContext::PrepareGraphSubmission(const RenderGraph& graph, RHICommandList& commands, RenderSubmissionUpdate& update)
{
    RDGSchedule schedule;

    RDGSubmissionGroup& group = schedule.groups.emplace_back();

    group.queue               = commands.GetContext()->GetContextType();

    group.queueEquivalenceId  = m_queueCapabilities.queueIds[size_t(group.queue)];

    for (const RDGCompiledNode& compiled : graph.m_compiledNodes)
    {
        group.passes.push_back({compiled.nodeId});
    }

    // The disabled/unsupported policy retains the conservative single-list fallback.
    const bool valid = PrepareScheduledSubmissionHistory(graph, schedule, update, true);

    return valid;
}

RHISubmissionResult RDGContext::SubmitRecordedGraph(RenderGraph&       graph,
                                                    RHICommandList&    commands,
                                                    RHIViewport*       viewport,
                                                    PendingSubmission* pending,
                                                    RHIBatchResult&    native)
{
    RenderSubmissionUpdate update;

    RHISubmissionResult result = RHISubmissionResult::eRejected;

    if (PrepareGraphSubmission(graph, commands, update))
    {
        RHICommandList* list = &commands;

        result = SubmitRecordedGroups(graph, update.schedule, update, MakeVecView(&list, 1), viewport, pending, native);
    }
    else if (AreSubmissionsBlocked())
    {
        result = RHISubmissionResult::eFatal;
    }

    return result;
}

void RDGContext::LogTransferSubmission(const RenderGraph& graph, RHICommandContextType queue, uint64_t serial)
{
    // Report actual accepted work once per route, rather than every upload or frame.
    if (queue == RHICommandContextType::eTransfer && !m_loggedTransferSubmission)
    {
        const char* mode =
            m_queueCapabilities.AreQueuesShared(RHICommandContextType::eTransfer, RHICommandContextType::eGraphics)
                ? "shared graphics queue (no transfer/graphics overlap)"
            : m_queueCapabilities.asyncSubmissionDependencies
                ? "async transfer (GPU timeline dependencies; no CPU completion wait)"
                : "synchronous transfer (CPU completion wait)";

        ZEN_LOG_INFO("Upload/transfer in use: {}; first submission serial={}", mode, serial);

        m_loggedTransferSubmission = true;
    }
    else if (queue == RHICommandContextType::eGraphics && !m_loggedGraphicsTransferSubmission
             && !graph.m_compiledXferPasses.empty() && graph.m_compiledGfxPasses.empty()
             && graph.m_compiledDispatchPasses.empty())
    {
        ZEN_LOG_INFO("Upload/transfer in use: graphics queue fallback; first submission serial={}", serial);

        m_loggedGraphicsTransferSubmission = true;
    }
}

RHIRenderingLayout* RDGContext::AcquireRenderingLayout()
{
    RHIRenderingLayout* layout = m_renderingLayoutPool.empty() ? ZEN_NEW() RHIRenderingLayout() : m_renderingLayoutPool.back();

    if (!m_renderingLayoutPool.empty())
    {
        m_renderingLayoutPool.pop_back();
    }

    *layout = RHIRenderingLayout{};

    return layout;
}

void RDGContext::ReleaseRenderingLayout(RHIRenderingLayout* layout)
{
    if (layout != nullptr)
    {
        *layout = RHIRenderingLayout{};

        m_renderingLayoutPool.push_back(layout);
    }
}

ResourceRetirement RDGContext::CaptureResourceRetirement() const
{
    ResourceRetirement result;

    // RDG preparation/recording only reads published progress; polling is owned by
    // frame boundaries, submissions, explicit collection, and completion waits.
    result.requiredSerials = m_pRHIExecutor->GetCachedSubmittedSerials();

    for (const PendingSubmission& pending : m_pendingSubmissions)
    {
        result.pending.push_back(pending.ticket);
    }

    return result;
}

bool RDGContext::IsResourceRetired(const ResourceRetirement& requirement) const
{
    return !AreSubmissionsBlocked() && requirement.IsCompleteAt(m_pRHIExecutor->GetCachedCompletedSerials());
}

RDGAsyncComputeEligibility RDGContext::ResolveAsyncComputeEligibility(const RenderGraph& graph, const RDGPassNode& node) const
{
    RDGAsyncComputeEligibility result = RDGAsyncComputeEligibility::eNotRequested;

    if (node.type == RDGNodeType::eGraphicsPass)
    {
        result = RDGAsyncComputeEligibility::eGraphicsPass;
    }
    else if (node.queuePreference == RDGQueuePreference::ePreferAsyncCompute)
    {
        switch (m_asyncComputeStatus)
        {
            case AsyncComputeStatus::eAvailable: result = RDGAsyncComputeEligibility::eEligible; break;
            case AsyncComputeStatus::eDisabled: result = RDGAsyncComputeEligibility::ePolicyDisabled; break;
            case AsyncComputeStatus::eComputeUnavailable: result = RDGAsyncComputeEligibility::eComputeUnavailable; break;
            case AsyncComputeStatus::eSharedGraphicsQueue: result = RDGAsyncComputeEligibility::eSharedGraphicsQueue; break;
            case AsyncComputeStatus::eDependenciesUnavailable:
                result = RDGAsyncComputeEligibility::eDependenciesUnavailable;
                break;
        }

        if (result == RDGAsyncComputeEligibility::eEligible
            && (!m_pRHIExecutor->GetQueueCopyCapabilities(RHICommandContextType::eAsyncCompute).compute
                || (node.type == RDGNodeType::eTransferPass
                    && !static_cast<const RDGTransferPass*>(node.pCompiledPass)->queueCapabilities.compute)))
        {
            result = RDGAsyncComputeEligibility::eUnsupportedCommands;
        }

        for (uint32_t i = 0; i < node.accessCount && result == RDGAsyncComputeEligibility::eEligible; ++i)
        {
            const RDGResourceManager::Allocation* allocation =
                graph.m_resourceManager.FindResourceByIdx(graph.m_accesses[node.accessOffset + i].resourceId);

            const RHIResource* resource = allocation->GetPhysicalResource();

            if (!RHIQueueSupportsStages(m_pRHIExecutor->GetQueueCopyCapabilities(RHICommandContextType::eAsyncCompute),
                                        graph.m_accesses[node.accessOffset + i].pipelineStages))
            {
                result = RDGAsyncComputeEligibility::eUnsupportedCommands;
            }
            else if (IsViewportResource(resource))
            {
                result = RDGAsyncComputeEligibility::eViewportResource;
            }
            else if (allocation->hasInitialState)
            {
                // This import contract supplies external state/visibility but no protocol
                // for transferring ownership or synchronizing an additional native queue.
                result = RDGAsyncComputeEligibility::eExternalState;
            }
            else if (resource != nullptr && !resource->IsAsyncComputeAccessible())
            {
                result = RDGAsyncComputeEligibility::eResourceUnavailable;
            }
        }
    }

    return result;
}

} // namespace zen::rc
