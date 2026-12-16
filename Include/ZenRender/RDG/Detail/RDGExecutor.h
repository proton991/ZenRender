#pragma once
#include "ZenRender/RDG/RDGMetrics.h"
#include "ZenRender/RDG/RDGPass.h"
#include "ZenFoundation/Templates/FlatHashMap.h"
#include "ZenRHI/DynamicRHI.h"
#include <unordered_set>

namespace zen::rc
{
class PipelineBatch;
class RDGContext;
struct RDGCompiledPass;
struct RDGGraphicsPass;
struct RDGDispatchPass;
struct RDGTransferPass;
struct RDGWriterVisibility
{
    bool                               hasWriter{false};
    RHIFlags<RHIAccessFlagBits>        access;
    RHIFlags<RHIPipelineStageFlagBits> stages;

    // Visibility is a set of (access, stage) pairs, not two independent mask unions.
    std::array<int64_t, kRHIAccessBitCount> visibleStages{};
};

struct RDGTextureResourceState
{
    RHIAccessMode                      accessMode{RHIAccessMode::eNone};
    RHITextureUsage                    usage{RHITextureUsage::eNone};
    RHIFlags<RHIPipelineStageFlagBits> pipelineStages{RHIPipelineStageFlagBits::eTopOfPipe};
    RDGWriterVisibility                writer;
};

struct RDGBufferResourceState
{
    RHIAccessMode                      accessMode{RHIAccessMode::eNone};
    RHIFlags<RHIBufferUsageFlagBits>   usage{};
    RHIFlags<RHIPipelineStageFlagBits> pipelineStages{RHIPipelineStageFlagBits::eTopOfPipe};
    RDGWriterVisibility                writer;
};

struct RDGAccelerationStructureResourceState
{
    RHIAccessMode                      accessMode{RHIAccessMode::eNone};
    RHIFlags<RHIPipelineStageFlagBits> pipelineStages{RHIPipelineStageFlagBits::eTopOfPipe};
    RDGWriterVisibility                writer;
};

struct RDGBufferContentRange
{
    uint64_t         begin{0};
    uint64_t         end{0}; // Exclusive.
    RDGContentStatus status{RDGContentStatus::eUnknown};
};

struct RDGResourceContent
{
    RDGContentStatus status{RDGContentStatus::eUnknown};

    // Content coverage only. Barrier/dependency range tracking is a later phase.
    HashMap<uint64_t, RDGContentStatus> textureSubresources;
    HeapVector<RDGBufferContentRange>   bufferRanges;
    bool                                hasProducedElements{false}; // Does not imply initialized unused capacity.

    // Retained with physical contents across graph rebuilds; invalidation resets it.
    bool unknownWarningLogged{false};
};

class ResourceStateTracker
{
public:
    // The base must outlive the overlay and stay unchanged until commit or rollback.
    explicit ResourceStateTracker(RDGMetrics* metrics = nullptr, const ResourceStateTracker* base = nullptr) :
        m_base(base), m_metrics(metrics)
    {}

    ResourceStateTracker(const ResourceStateTracker&) = default;

    ResourceStateTracker(ResourceStateTracker&&)      = default;

    ResourceStateTracker& operator=(ResourceStateTracker other)
    {
        m_contents                    = std::move(other.m_contents);

        m_textureStates               = std::move(other.m_textureStates);

        m_bufferStates                = std::move(other.m_bufferStates);

        m_accelerationStructureStates = std::move(other.m_accelerationStructureStates);

        m_removed                     = std::move(other.m_removed);

        m_base                        = other.m_base;

        // Keep the receiving executor's metrics and invalidate plans on assignment/rollback.
        // Independent trackers can have the same numeric revision but different contents.
        ++m_revision;

        return *this;
    }

    RDGTextureResourceState GetTextureState(const RHITexture* pTexture) const;

    RDGBufferResourceState GetBufferState(const RHIBuffer* pBuffer) const;

    RDGAccelerationStructureResourceState GetAccelerationStructureState(const RHIAccelerationStructure* structure) const;

    void UpdateTextureState(const RHITexture*                  pTexture,
                            RHIAccessMode                      accessMode,
                            RHITextureUsage                    usage,
                            RHIFlags<RHIPipelineStageFlagBits> pipelineStages);

    void UpdateBufferState(const RHIBuffer*                   pBuffer,
                           RHIAccessMode                      accessMode,
                           RHIFlags<RHIBufferUsageFlagBits>   usage,
                           RHIFlags<RHIPipelineStageFlagBits> pipelineStages);

    void UpdateAccelerationStructureState(const RHIAccelerationStructure*    structure,
                                          RHIAccessMode                      accessMode,
                                          RHIFlags<RHIPipelineStageFlagBits> pipelineStages);

    RDGResourceContent GetContents(const RHIResource* resource) const;

    void SetContents(const RHIResource* resource, const RDGResourceContent& contents);

    // Explicit invalidation can advance the revision even when no state was tracked.
    void RemoveResourceState(uint64_t resourceId, bool invalidatePlans = false);

    // Consume only the transaction's changes, leaving unrelated entries in place.
    void CommitOverlay(ResourceStateTracker&& overlay);

    uint64_t GetRevision() const
    {
        return m_revision;
    }

private:
    friend class RenderGraph;
    friend struct RDGSubmissionTestAccess;
    uint64_t m_revision{0};

    bool HasResourceState(uint64_t resourceId) const;

    // Graph accesses have already been observed by metrics. External updates invalidate history.
    void SetTextureState(const RHITexture* texture, const RDGTextureResourceState& state);

    void SetBufferState(const RHIBuffer* buffer, const RDGBufferResourceState& state);

    void SetAccelerationStructureState(const RHIAccelerationStructure*              structure,
                                       const RDGAccelerationStructureResourceState& state);

    const ResourceStateTracker*           m_base{nullptr};
    std::unordered_set<uint64_t>          m_removed;
    HashMap<uint64_t, RDGResourceContent> m_contents;
    RDGMetrics*                           m_metrics{nullptr};

    // Resource StableId as Key
    HashMap<uint64_t, RDGTextureResourceState>               m_textureStates;
    HashMap<uint64_t, RDGBufferResourceState>                m_bufferStates;
    HashMap<uint64_t, RDGAccelerationStructureResourceState> m_accelerationStructureStates;
};

class RenderGraph;
struct RDGCompiledNode;
struct RDGDebugSnapshot;

class RDGExecutor
{
public:
    explicit RDGExecutor(RDGContext* pDevice = nullptr) : m_context(pDevice), m_resourceStateTracker(&m_metrics) {}

    RDGExecutor(const RDGExecutor&)            = delete;

    RDGExecutor& operator=(const RDGExecutor&) = delete;

    // CPU recording harness: updates this executor's recording history, without publishing
    // extractions. Use RDGContext::Submit for submission and publication.
    bool Execute(RenderGraph* pGraph, RHICommandList* pCmdList);

    // CPU recording only. Lists are indexed by schedule group ID and remain caller-owned.
    bool ExecuteGroups(RenderGraph*                            graph,
                       VectorView<RHICommandList*>             lists,
                       RDGSchedule&                            recordedSchedule,
                       VectorView<const RDGExternalQueueState> externalStates = {});

    bool Prepare(RenderGraph* pGraph);

    RDGMetrics& GetMetrics()
    {
        return m_metrics;
    }

    const RDGMetrics& GetMetrics() const
    {
        return m_metrics;
    }

    ResourceStateTracker& GetResourceStateTracker()
    {
        return m_resourceStateTracker;
    }

    const ResourceStateTracker& GetResourceStateTracker() const
    {
        return m_resourceStateTracker;
    }

private:
    friend class RDGContext;
    friend struct RDGExecutionPlanTestAccess;

    // One CPU execution only. The borrowed graph must stay alive through submission.
    struct ExecutionPlan
    {
        ExecutionPlan()                                = default;

        ExecutionPlan(const ExecutionPlan&)            = delete;

        ExecutionPlan& operator=(const ExecutionPlan&) = delete;

        RenderGraph*          graph{nullptr};
        uint64_t              executorIdentity{0};
        uint64_t              buildGeneration{0};
        uint64_t              preparationSerial{0};
        uint64_t              stateRevision{0};
        double                prepareCPUUs{0};
        RDGPassCompileTimings passTimings;
        uint32_t              preparationPasses{0};
        bool                  precompiled{false};
        bool                  transfer{false};
        RDGSchedule           schedule;
        bool                  consumed{true};
    };

    bool PrepareExecution(RenderGraph* graph, ExecutionPlan& plan);

    bool RefreshExecution(ExecutionPlan& plan);

    bool CheckExecutionPlan(const ExecutionPlan& plan);

    bool ExecutePrepared(ExecutionPlan&                              plan,
                         RHICommandList*                             cmdList,
                         const std::function<RHISubmissionResult()>& submit           = {},
                         bool                                        deferPublication = false);

    bool BuildExecutionPlan(ExecutionPlan& plan);

    bool ExecutePreparedGroups(ExecutionPlan&                              plan,
                               VectorView<RHICommandList*>                 lists,
                               VectorView<const RDGExternalQueueState>     externalStates   = {},
                               const std::function<RHISubmissionResult()>& submit           = {},
                               bool                                        deferPublication = false);

    bool BuildGroupBarriers(ExecutionPlan&                          plan,
                            VectorView<const RDGExternalQueueState> externalStates,
                            HeapVector<RDGCompiledNode>&            nodes);

    bool ExecuteTransaction(ExecutionPlan&                              plan,
                            VectorView<RHICommandList*>                 lists,
                            bool                                        grouped,
                            VectorView<const RDGExternalQueueState>     externalStates,
                            const std::function<RHISubmissionResult()>& submit,
                            bool                                        deferPublication);

    RDGContext* m_context{nullptr};

    static uint64_t NextIdentity()
    {
        static std::atomic<uint64_t> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t m_identity{NextIdentity()};

    bool CompileGraph(RenderGraph* pGraph);

    bool CompileGraphInternal(RenderGraph* pGraph, PipelineBatch* batch = nullptr);

    bool AttachGraphBarriers(RenderGraph* pGraph);

    ResourceStateTracker m_resourceStateTracker;
    RDGMetrics           m_metrics;
    // Covers recording, submission, and commit/rollback of private tracker copies.
    bool m_executing{false};

    FlatHashMap<RHIBuffer*, RDGBufferResourceState>                               m_frameBufferStates;
    FlatHashMap<RHIAccelerationStructure*, RDGAccelerationStructureResourceState> m_frameAccelerationStructureStates;
    FlatHashMap<RHITexture*, RDGTextureResourceState>                             m_frameTextureStates;
};

/*****************************/
/********* RDGNodes **********/
/*****************************/

struct RDGNodeBase
{
    RDG_ID                             id{-1};
    NameID                             tag;
    RDGNodeType                        type{RDGNodeType::eNone};
    RDGQueuePreference                 queuePreference{RDGQueuePreference::eDefault};
    RHIFlags<RHIPipelineStageFlagBits> selfStages;
    uint32_t                           accessOffset{0};
    uint32_t                           accessCount{0};
};

struct RDGPassNode : RDGNodeBase
{
    RDGCompiledPass* pCompiledPass{nullptr};
    int32_t          passDescIdx{-1};
    int32_t          cmdLambdaIdx{-1};

    // Recording can interleave passes. End() flattens these into the compiled access array.
    HeapVector<RDGAccess>        pendingAccesses;
    HeapVector<RDGVersionAccess> versionAccesses;
    HeapVector<RDGContentAccess> contentAccesses;
    bool                         requireDefinedContents{false};
    bool                         neverCull{false};
    bool                         live{true};
    NameID                       instanceLabel;
    NameID                       featureInstance;
    uint64_t                     view{0};
    RDGRetention                 retention{RDGRetention::eCulled};
    int32_t                      retainedBy{-1};
};

struct RDGCompiledNode
{
    RDG_ID                             nodeId{-1};
    RDGQueuePreference                 queuePreference{RDGQueuePreference::eDefault};
    RDGAsyncComputeEligibility         asyncComputeEligibility{RDGAsyncComputeEligibility::eNotRequested};
    RHICommandContextType              plannedQueue{RHICommandContextType::eGraphics};
    uint32_t                           submissionGroup{UINT32_MAX};
    RHIFlags<RHIPipelineStageFlagBits> prologueSrcStages;
    RHIFlags<RHIPipelineStageFlagBits> prologueDstStages;
    uint32_t                           initialBarrierCount{0};
    HeapVector<RDGAccess>              initialResourceAccesses;
    HeapVector<RHIMemoryTransition>    prologueMemoryTransitions;
    HeapVector<RHIBufferTransition>    prologueBufferTransitions;
    HeapVector<RHITextureTransition>   prologueTextureTransitions;
};
} // namespace zen::rc
