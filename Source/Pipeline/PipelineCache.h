#pragma once

#include "ZenRender/Pipeline/PipelineCacheMetrics.h"
#include "ZenRender/Pipeline/PipelineWarmup.h"
#include "ZenFoundation/Templates/LRUCache.h"
#include "ZenFoundation/Templates/SmallVector.h"
#include "ZenRHI/RHIResource.h"
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
#    include "ZenRHI/RHICommandListExecutor.h"
#endif
#include <functional>

namespace zen
{
class DynamicRHI;
}

namespace zen::rc
{
// Only the render owner mutates this cache. Eviction and invalidation transfer
// ownership to the context for retirement. Drain all uses before destruction.
class PipelineCache
{
public:
    enum class Request
    {
        eLive,
        eWarmup
    };

    PipelineCache(DynamicRHI& rhi, std::function<void(RHIPipeline*)> deferDestroy);
    ~PipelineCache();

    PipelineCache(const PipelineCache&)            = delete;
    PipelineCache& operator=(const PipelineCache&) = delete;

    RHIPipeline* GetOrCreateGfxPipeline(const RHIGfxPipelineStates&                            states,
                                        RHIShader*                                             shader,
                                        const RHIRenderingLayout*                              layout,
                                        const HashMap<uint32_t, RHIShaderSpecializationValue>& constants,
                                        bool                                                   timed,
                                        Request                                                request = Request::eLive);
    RHIPipeline* GetOrCreateComputePipeline(RHIShader* shader, bool timed, Request request = Request::eLive);
    RHIPipeline* GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info,
                                               bool                                   timed,
                                               Request                                request = Request::eLive);
    void         Invalidate(const RHIShader* shader = nullptr);
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    PipelinePreparationResult TryPreparePipeline(RHICommandListExecutor& executor, const RHIComputePipelineCreateInfo& info);
    PipelinePreparationResult TryPreparePipeline(RHICommandListExecutor& executor, const RHIRayTracingPipelineCreateInfo& info);
    PipelinePreparationResult TryPreparePipeline(RHICommandListExecutor&                                executor,
                                                 const RHIGfxPipelineCreateInfo&                        info,
                                                 const HashMap<uint32_t, RHIShaderSpecializationValue>& constants);
#endif

    const PipelineCacheMetrics& GetPipelineCacheMetrics() const
    {
        return m_pipelineMetrics;
    }

    void SetFrameNumber(uint64_t frameNumber)
    {
        m_frameNumber = frameNumber;
    }

    void                 SetPipelineWarmupCollection(bool enabled, uint64_t configuration = 0);
    PipelineWarmupStatus ExportPipelineWarmup(HeapVector<uint8_t>& bytes) const;
    PipelineWarmupResult ImportPipelineWarmup(std::span<const uint8_t>    bytes,
                                              std::span<RHIShader* const> shaders,
                                              uint64_t                    configuration = 0,
                                              PipelineBatch*              batch         = nullptr);

private:
    friend class PipelineBatch;
    friend struct PipelineCacheTestAccess;
    using Specializations = HashMap<uint32_t, RHIShaderSpecializationValue>;

    // Keep object identity separate. Only canonical state words are persisted.
    struct PipelineKey
    {
        uint64_t                                                   shaderId;
        SmallVector<uint32_t, 64 + 20 * MAX_NUM_COLOR_ATTACHMENTS> words;
        size_t                                                     hash{0};
        // Derived from the encoded fields. A backend may accept a layout that cannot be replayed.
        bool validForWarmup{true};

        explicit PipelineKey(const RHIShader& shader, RHIPipelineType type);
        void                       AddWord(uint32_t value);
        void                       Field(const RHIRenderTarget& target);
        template <typename T> void Field(T value);
        bool                       operator==(const PipelineKey& other) const
        {
            return shaderId == other.shaderId && words.size() == other.words.size()
                && std::equal(words.begin(), words.end(), other.words.begin());
        }
    };

    struct PipelineKeyHasher
    {
        size_t operator()(const PipelineKey& key) const
        {
            return key.hash;
        }
    };

    struct Entry
    {
        RHIPipeline* pipeline;
        bool         collected{false};
        bool         used{};
    };

    struct PipelineFailure
    {
        uint32_t consecutive{0};
        uint64_t retryFrame{0};
    };

    static PipelineKey MakePipelineKey(RHIShader*                  shader,
                                       const RHIGfxPipelineStates* states,
                                       const RHIRenderingLayout*   layout,
                                       const Specializations&      constants);
    static PipelineKey MakePipelineKey(const RHIRayTracingPipelineCreateInfo& info);
    static PipelineKey MakeGraphicsKey(const RHIShader&                                     shader,
                                       const RHIGfxPipelineStates&                          states,
                                       const RHIRenderingLayout&                            layout,
                                       std::span<const RHIShaderCreateInfo::Specialization> sorted);
    template <typename MakeKey, typename Create>
    RHIPipeline*    GetOrCreate(RHIShader* shader, bool timed, Request request, MakeKey makeKey, Create create);
    void            RecordPipelineFailure(const PipelineKey& key);
    static uint64_t TraceKey(const PipelineKey& key, const RHIShader& shader);
    void            Collect(const PipelineKey& key, const RHIShader& shader);

    static constexpr size_t   kPipelineCacheCapacity  = 256;
    static constexpr size_t   kPendingCapacity        = 32;
    static constexpr size_t   kFailedPipelineCapacity = 64;
    static constexpr uint32_t kMaxPipelineRetryShift  = 8;
    using ResidentCache                               = LRUCache<PipelineKey, Entry, PipelineKeyHasher>;
    using FailureCache                                = LRUCache<PipelineKey, PipelineFailure, PipelineKeyHasher>;

    ResidentCache::iterator Publish(PipelineKey&& key, RHIPipeline* pipeline);
    void                    CollectOnce(ResidentCache::iterator it, const RHIShader& shader);

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    using PendingCache = LRUCache<PipelineKey, RHIPipelineTicket, PipelineKeyHasher>;
    template <class Queue> PipelinePreparationResult Prepare(PipelineKey&& key, const RHIShader& shader, Queue queue);
    PipelinePreparationResult PollPreparation(PendingCache::iterator pending, PipelineKey&& key, const RHIShader& shader);
    RHIWaitResult             Resolve(PendingCache::iterator pending, RHIResourcePtr<RHIPipeline>& output, bool wait);
#endif

    DynamicRHI&                       m_rhi;
    RHIDeviceRuntime&                 m_runtime;
    std::function<void(RHIPipeline*)> m_deferDestroy;
    uint64_t                          m_frameNumber{0};
    PipelineCacheMetrics              m_pipelineMetrics;
    ResidentCache                     m_pipelineCache;
    FailureCache                      m_failedPipelines{kFailedPipelineCapacity};
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    // Never evict an unconsumed ticket to admit another request.
    PendingCache m_pending{kPendingCapacity};
#endif

    bool                             m_trace{};
    bool                             m_collecting{false};
    uint64_t                         m_configuration{0};
    HeapVector<HeapVector<uint32_t>> m_descriptions;
};
} // namespace zen::rc
