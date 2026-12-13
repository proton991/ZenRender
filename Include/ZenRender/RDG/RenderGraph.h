#pragma once
#include <unordered_set>
#include "ZenRHI/RHICommon.h"
#include "ZenRHI/DynamicRHI.h"
#include "ZenFoundation/Templates/BitField.h"
#include "ZenFoundation/Templates/FlatHashMap.h"
#include "ZenFoundation/Templates/HashMap.h"
#include "ZenFoundation/Templates/NameID.h"
#include "ZenFoundation/Utils/Errors.h"
#include "ZenFoundation/Templates/ArenaVector.h"
#include "ZenFoundation/Templates/HeapVector.h"
#include "ZenFoundation/Memory/PagedAllocator.h"
#include "ZenFoundation/Memory/PoolAllocator.h"
#include "RDGDefs.h"
#include "RDGSchedule.h"
#include "RDGResourceManager.h"
#include "RDGPass.h"
#include "Detail/RDGExecutor.h"
#include "RDGMetrics.h"
#include <array>
#include <functional>

namespace zen
{
class RHICommandList;
}

namespace zen::rc
{
template <typename T> using RDGVector = ArenaVector<T, PoolAllocator<LinearAllocator>>;

enum class RDGExecutionState : uint8_t
{
    eIdle,
    eBuilding,
    eRecorded,
    eCompiled,
    eExecuting,
    eInvalid,
};

struct RDGCompileStats
{
    uint32_t nodeCount{0};
    uint32_t passCount{0};
    uint32_t resourceCount{0};
    uint32_t dependencyBarrierCount{0};
    uint32_t dependencyEdgeCount{0};
    uint32_t culledPassCount{0};
    uint32_t liveResourceCount{0};
    uint32_t reusedAllocationCount{0};
};

class RenderGraph
{
public:
    using ShaderResolver = std::function<RHIShader*(NameID)>;
    RenderGraph(RDGContext& context, NameID tag);
    RenderGraph(const RenderGraph&)            = delete;
    RenderGraph& operator=(const RenderGraph&) = delete;

    ~RenderGraph()
    {
        Destroy();
    }

    RDGShaderPassCmdRecorder AddGraphicsPass(RDGGraphicsPassDesc desc);

    RDGShaderPassCmdRecorder AddComputePass(RDGComputePassDesc desc);

    RDGShaderPassCmdRecorder AddRayTracingPass(RDGRayTracingPassDesc desc);

    RDGTransferPassCmdRecorder AddTransferPass(NameID passName);

    // The logical texture of a preceding, named color or depth output in this build.
    RDGTexture GetAttachment(NameID outputTag);

    // Set before compilation of a recorded graph submitted for presentation.
    bool RequirePresentationState(RHITexture* texture);

    // Preparation result with logical queue/layout requirements; native submission is separate.
    const RDGSchedule& GetSchedule() const
    {
        return m_schedule;
    }

    // Imports are retained from declaration through Reset/Begin/destruction. Submitted uses
    // retire through the execution device, which must outlive this graph.
    bool Reset();

    bool Begin();

    bool End();

    void SetSceneDispatch(bool scene)
    {
        m_sceneDispatch = scene;
    }

    const HeapVector<RDGResult>& GetWarnings() const
    {
        return m_warnings;
    }

    // Resource-version edges, including reasons sharing the same node pair.
    // GetSchedule() additionally includes layout requirements and group ordering.
    // Available after compilation; cleared on Begin/Reset. IDs refer to this build only.
    const HeapVector<RDGDependency>& GetDependencies() const
    {
        return m_dependencies;
    }

    const RDGResult& GetResult() const
    {
        return m_result;
    }

    RDGExecutionState GetExecutionState() const
    {
        return m_executionState;
    }

    RDGResourceManager* GetResourceManager()
    {
        return &m_resourceManager;
    }

    const RDGCompileStats& GetCompileStats() const
    {
        return m_compileStats;
    }

    // Diagnostic comparison switches; set before recording. Renderer interfaces do not change.
    bool SetOptimizations(bool cullPasses, bool reuseAllocations);

private:
    friend class Renderer;
    friend class RDGExecutor;
    friend class RDGMetrics;
    friend struct RDGDebugSnapshot;
    friend class RDGPassCompiler;
    friend class RDGContext;
    friend class RDGPassCmdEncoder;
    friend class RDGResourceManager;
    friend struct RDGExecutionPlanTestAccess;

    bool BelongsTo(const RDGContext& context) const;
    bool HasDeclaredWrite(RDGResource resource, size_t firstPass) const;
    void LabelPasses(size_t firstPass, NameID instance, uint64_t view);
    bool Owns(const RHIResource* resource) const;
    bool Fail(RDGErrorCode code, const std::string& message);

    // Builds the failure message only when the check fails.
    bool Check(bool condition, RDGErrorCode code, std::string_view message);

    template <typename... Args>
    bool CheckFormat(bool condition, RDGErrorCode code, fmt::format_string<Args...> format, Args&&... args)
    {
        return m_result && (condition || Fail(code, fmt::format(format, std::forward<Args>(args)...)));
    }

    template <typename... Args>
    bool CheckPass(bool condition, RDGErrorCode code, NameID tag, fmt::format_string<Args...> format, Args&&... args)
    {
        return m_result
            && (condition
                || Fail(code, fmt::format("Pass '{}': {}", tag.CStr(), fmt::format(format, std::forward<Args>(args)...))));
    }

    void ReleaseCompiledShaderPasses();

    RDGGraphicsPass* AcquireGraphicsPass();

    RDGDispatchPass* AcquireDispatchPass();

    void TrimCompiledPassStorage();

    RDGTexture FindAttachment(NameID outputTag) const;
    bool       ResolveProducerOutputs(RDGPassDescBase& desc);
    RHIShader* ValidatePassDescription(const RDGPassDescBase& desc, RHIPipelineType type);

    RDGShaderPassCmdRecorder AddDispatchPass(RDGDispatchPassDesc desc);
    bool                     ValidateGraphicsVariants(RDGGraphicsPassDesc& desc, const RHIShader& base);

    struct PassBindingValidator;

    RHIShader* ResolveShader(NameID programName, RHIShader* shader) const;
    bool       ValidateShaderIdentity(NameID programName, RHIShader* shader, NameID passTag);

    bool ValidateShaderIdentities();

    bool ValidateGraphicsDescription(const RDGGraphicsPassDesc& desc);

    bool CheckRecorder(const RDGPassNode* node, uint64_t generation);

    bool ValidateTextureRange(const RDGResourceManager::Allocation* resource, const RHITextureSubresourceRange& range);

    static void SetPipelineStatesForPassNode(RDGPassNode* pPassNode, RHIFlags<RHIPipelineStageFlagBits> inStageFlags);

    bool DeclareTextureAccessForPass(const RDGPassNode*                    pPassNode,
                                     const RDGResourceManager::Allocation* pResource,
                                     RHITextureUsage                       usage,
                                     const RHITextureSubresourceRange&     range,
                                     RHIAccessMode                         accessMode,
                                     RHIFlags<RHIPipelineStageFlagBits>    shaderStages = {},
                                     RDGContentEffect                      intent       = RDGContentEffect::eAutomatic,
                                     bool                                  fullCoverage = true,
                                     bool                                  discardAfter = false,
                                     RDGResource                           value        = {});

    bool DeclareBufferAccessForPass(const RDGPassNode*                    pPassNode,
                                    const RDGResourceManager::Allocation* pResource,
                                    RHIFlags<RHIBufferUsageFlagBits>      usage,
                                    RHIAccessMode                         accessMode,
                                    RHIFlags<RHIPipelineStageFlagBits>    shaderStages = {},
                                    RDGContentEffect                      intent       = RDGContentEffect::eAutomatic,
                                    bool                                  fullCoverage = true,
                                    bool                                  discardAfter = false,
                                    RDGResource                           value        = {});

    bool DeclareAccelerationStructureAccessForPass(const RDGPassNode*                    node,
                                                   const RDGResourceManager::Allocation* resource,
                                                   RHIAccessMode                         accessMode,
                                                   RHIFlags<RHIPipelineStageFlagBits>    stages,
                                                   RDGContentEffect                      intent = RDGContentEffect::eAutomatic);

    bool DeclareResourceAccessForPass(const RDGPassNode*                    node,
                                      const RDGResourceManager::Allocation* resource,
                                      RDGAccess                             access,
                                      RDGContentEffect                      intent,
                                      bool                                  fullCoverage = true,
                                      bool                                  discardAfter = false,
                                      RDGResource                           value        = {});

    bool DeclareContentAccess(const RDGPassNode*                    node,
                              const RDGResourceManager::Allocation* resource,
                              RDGContentEffect                      intent,
                              const RHITextureSubresourceRange&     range        = {},
                              bool                                  fullCoverage = true,
                              bool                                  discardAfter = false);

    template <typename Output> bool ResolveAttachment(Output& output);

    template <typename Output> bool ValidateAttachment(const RDGGraphicsPassDesc&  desc,
                                                       std::unordered_set<NameID>& tags,
                                                       const Output&               out,
                                                       bool                        depth,
                                                       uint32_t                    slot);

    template <typename Pass> void ReleaseCompiledPass(Pass* pass, HeapVector<Pass*>& idle);

    bool DeclareTextureBindings(RDGPassNode*                         node,
                                const RDGPassDescBase*               desc,
                                const RHIShader*                     shader,
                                const HeapVector<RDGTextureBinding>& bindings,
                                RHITextureUsage                      usage);

    bool ApplyContentStatus(const RDGPassNode*           node,
                            const RDGContentAccess&      access,
                            bool                         read,
                            bool                         write,
                            RDGContentStatus             produced,
                            std::unordered_set<int32_t>& warned,
                            RDGContentStatus&            status);

    bool ApplyContentAccess(std::unordered_set<int32_t>& warned,
                            const RDGPassNode*           node,
                            const RDGContentAccess&      access,
                            bool                         read,
                            bool                         write);

    bool ValidateContents(const ResourceStateTracker& tracker);

    void CommitContents(ResourceStateTracker& tracker);

    bool ResolveAttachments(RDGGraphicsPassDesc& desc);

    bool DeclarePassBindingAccess(RDGPassNode* pPassNode, RHIShader* pShaderProgram, RDGPassDescBase* pPassDesc);

    bool Execute(VectorView<RHICommandList*>  lists,
                 ResourceStateTracker&        resourceStateTracker,
                 HeapVector<RDGCompiledNode>& nodes,
                 bool                         grouped);

    bool CanExecuteOnTransferQueue(const ResourceStateTracker& resourceStateTracker) const;

    void Destroy();

    void ResetBuildState();

    void DestroyNode(RDGNodeBase* pNode);

    static uint64_t CreateNodePairKey(const RDG_ID& nodeId1, const RDG_ID& nodeId2)
    {
        uint64_t key  = static_cast<uint64_t>(static_cast<uint32_t>(nodeId1)) << 32;
        key          |= static_cast<uint32_t>(nodeId2);

        return key;
    }

    bool RunNode(RDGNodeBase* pNode);

    bool ExecuteGraphicsPass(RDGGraphicsPass* pPass, uint32_t cmdLambdaIdx);

    bool ExecuteDispatchPass(RDGCompiledPass* pPass, uint32_t cmdLambdaIdx);

    bool ExecuteTransferPass(RDGTransferPass* pPass, uint32_t cmdLambdaIdx);

    uint32_t AddPassCmdLambda(std::function<void(RDGPassCmdEncoder&)> lambda)
    {
        const uint32_t index = static_cast<uint32_t>(m_passCmdLambdas.size());
        m_passCmdLambdas.push_back(std::move(lambda));

        return index;
    }

    void AddDependency(HeapVector<HeapVector<uint32_t>>& adjacency, HashMap<uint64_t, bool>& edges, RDGDependency dependency);

    bool DeclareVersionAccess(const RDGPassNode*                    node,
                              const RDGResourceManager::Allocation* resource,
                              RDGResource                           value,
                              RHIAccessMode                         mode);

    bool BuildVersionDependencies(HeapVector<HeapVector<uint32_t>>& adjacency, HashMap<uint64_t, bool>& edges);

    bool ReportDependencyCycle(const HeapVector<HeapVector<uint32_t>>& adjacency);

    bool FinalizeResourceVersions();

    bool SortNodesByVersion();

    void OrderNodesForQueues(const HeapVector<HeapVector<uint32_t>>& adjacency);

    void DetermineLiveness();

    bool m_cullPasses{true};
    bool m_reuseAllocations{true};

    // Survives Reset: pooled native objects retain this executor's physical state history.
    uint64_t m_executorIdentity{0};

    void BuildCompiledNodeList();

    bool BuildSchedule(const ResourceStateTracker& tracker, bool transferCompatible);

    bool CanPlanOnTransferQueue(const ResourceStateTracker& tracker) const;

    void BuildScheduleDependencies(const ResourceStateTracker& tracker);

    void BuildSubmissionGroups(bool transferCompatible);

    bool OrderSubmissionGroups();

    bool ValidateSchedule();

    HeapVector<uint32_t> GetResourceQueueMasks() const;

    RDGAccess GetInitialScheduleAccess(RDG_ID resource, const ResourceStateTracker& tracker) const;

    bool AddResourceAccess(RDGPassNode* pNode, RDGResourceManager::Allocation* pResource, const RDGAccess& access);

    void EmitCompiledNodeBarriers(RDGCompiledNode& compiledNode, ResourceStateTracker& resourceStateTracker);

    void UpdateResourceStatesForNodeAccesses(const RDGCompiledNode& compiledNode, ResourceStateTracker& resourceStateTracker);

    bool ValidateCompiledGraph();

    template <class T>
        requires std::derived_from<T, RDGNodeBase>
    T* AllocNode(size_t nodeSize)
    {
        // uint32_t nodeDataOffset = m_nodeData.size();
        // m_nodeDataOffset.push_back(nodeDataOffset);
        // m_nodeData.resize(m_nodeData.size() + nodeSize);
        // T* newNode = reinterpret_cast<T*>(&m_nodeData[nodeDataOffset]);
        T* pNewNode = static_cast<T*>(m_poolAlloc.Alloc(nodeSize));
        new (pNewNode) T();
        // *newNode   = T();

        pNewNode->id = m_nodeCount;
        m_nodeCount++;
        m_nodes.push_back(pNewNode);

        return pNewNode;
    }

    const RDGNodeBase* GetNodeBaseById(const RDG_ID& nodeId) const
    {
        return m_nodes[static_cast<uint32_t>(nodeId)];
    }

    RDGNodeBase* GetNodeBaseById(const RDG_ID& nodeId)
    {
        return m_nodes[static_cast<uint32_t>(nodeId)];
    }

    template <class T>
        requires std::derived_from<T, RDGNodeBase>
    static RDGNodeBase* ToBaseNode(T* pDerived)
    {
        return static_cast<RDGNodeBase*>(pDerived);
    }

    template <class T>
        requires std::derived_from<T, RDGNodeBase>
    static const RDGNodeBase* ToBaseNode(const T* pDerived)
    {
        return static_cast<RDGNodeBase*>(pDerived);
    }

    NameID         m_rdgTag;
    DynamicRHI*    m_rhi;
    ShaderResolver m_resolveShader;

    RDGContext* m_context{nullptr};

    RHICommandList*   m_pCmdList{nullptr};
    bool              m_sceneDispatch{false};
    RDGDebugSnapshot* m_debugCapture{nullptr};  // Scoped by the presenting execution only.
    RDGMetrics*       m_activeMetrics{nullptr}; // Active for captures or continuous validation.

    PoolAllocator<LinearAllocator> m_poolAlloc;

    RDGResourceManager m_resourceManager;

    // nodes
    bool AppendRequiredFinalStates();

    bool ValidateRequiredFinalStates();

    uint32_t                    m_nodeCount{0};
    HeapVector<RDG_ID>          m_sortedNodes;
    HeapVector<RDGCompiledNode> m_compiledNodes;
    HeapVector<RDGNodeBase*>    m_nodes;

    HeapVector<uint32_t>      m_inDegrees;
    HeapVector<RDGDependency> m_dependencies;
    RDGSchedule               m_schedule;

    HashMap<NameID, RDGTexture> m_attachments;

    HeapVector<RDGAccess> m_accesses;

    // RDG pass data
    HeapVector<RDGGraphicsPassDesc> m_pendingGfxPassDescs;
    HeapVector<RDGDispatchPassDesc> m_pendingDispatchPassDescs;
    HeapVector<RDGTransferPassDesc> m_pendingTransferPassDescs;

    HeapVector<RDGGraphicsPass*> m_compiledGfxPasses;
    HeapVector<RDGDispatchPass*> m_compiledDispatchPasses;
    HeapVector<RDGTransferPass*> m_compiledXferPasses;

    // CPU scratch storage only; every reuse resolves current bindings and pipeline identities.
    // Bound idle object/vector payload per graph, independently of the native resource pool.
    static constexpr size_t      cMaxIdlePassCount = 256;
    static constexpr size_t      cMaxIdlePassBytes = 1024 * 1024;
    HeapVector<RDGGraphicsPass*> m_idleGfxPasses;
    HeapVector<RDGDispatchPass*> m_idleDispatchPasses;
    size_t                       m_idlePassBytes{0};

    // RDG pass command lambdas
    HeapVector<std::function<void(RDGPassCmdEncoder&)>> m_passCmdLambdas;

    // RDG states
    RDGExecutionState              m_executionState{RDGExecutionState::eIdle};
    RDGResult                      m_result;
    HeapVector<RDGResult>          m_warnings;
    HeapVector<RDGResult>          m_pendingContentWarnings;
    HeapVector<RDGResourceContent> m_finalContents;
    RDG_ID                         m_currentNode;
    bool                           m_inExecution{false};
    uint64_t                       m_buildGeneration{0};
    uint64_t                       m_preparationSerial{0}; // Also invalidates plans prepared by another executor.
    uint32_t                       m_openTransferRecorders{0};
    RDGCompileStats                m_compileStats;
    RDGPassCompileTimings          m_passCompileTimings;
    uint32_t                       m_recordedInitBarrierCount{0};

    friend class RDGShaderPassCmdRecorder;
    friend class RDGTransferPassCmdRecorder;
};
} // namespace zen::rc
