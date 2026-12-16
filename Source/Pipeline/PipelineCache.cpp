#include "PipelineCache.h"
#include "PipelineFields.h"
#include "ZenFoundation/Utils/MetricsLogger.h"
#include "ZenRHI/DynamicRHI.h"
#include <algorithm>
#include <bit>
#include <optional>
#include "ZenRHI/RHIDeviceDesc.h"
#include <chrono>

namespace zen::rc
{
namespace
{
int64_t TraceTime()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

using SortedConstants = SmallVector<RHIShaderCreateInfo::Specialization, 8>;

SortedConstants SortConstants(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    SortedConstants sorted;
    sorted.reserve(constants.size());
    for (const HashMap<uint32_t, RHIShaderSpecializationValue>::value_type& item : constants)
    {
        sorted.emplace_back(item.first, item.second);
    }
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

bool ValidGraphicsLayout(const RHIGfxPipelineStates& states, const RHIRenderingLayout* layout, const RHIDeviceRuntime& runtime)
{
    bool valid = layout && layout->numColorRenderTargets <= MAX_NUM_COLOR_ATTACHMENTS
              && states.colorBlendState.attachmentIdx <= MAX_NUM_COLOR_ATTACHMENTS
              && pipeline::RenderAreaFits(layout->renderArea, 0);
    for (uint32_t index = 0; valid && index < layout->GetTotalNumRenderTargets(); ++index)
    {
        const RHIRenderTarget& target =
            index < layout->numColorRenderTargets ? layout->colorRenderTargets[index] : layout->depthStencilRenderTarget;
        valid = (!target.pTexture || target.pTexture->GetRuntime() == &runtime)
             && (!target.pTextureView
                 || (target.pTexture && target.pTextureView->GetRuntime() == &runtime
                     && target.pTextureView->GetTexture() == target.pTexture));
    }
    return valid;
}

template <class Cache> void EraseRequests(Cache& cache, std::optional<uint64_t> shaderId)
{
    if (shaderId)
    {
        for (auto it = cache.begin(); it != cache.end();)
        {
            it = it->first.shaderId == *shaderId ? cache.erase(it) : std::next(it);
        }
    }
    else
    {
        cache.clear();
    }
}

RHIPipeline* CreateGraphicsPipeline(DynamicRHI&                                            rhi,
                                    RHIShader*                                             shader,
                                    const RHIGfxPipelineStates&                            states,
                                    const RHIRenderingLayout*                              layout,
                                    const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    // Specialization belongs to the PSO. A successful pipeline retains its shader.
    RHIResourcePtr<RHIShader> specialized;
    if (!constants.empty())
    {
        RHIShaderCreateInfo info = shader->GetCreateInfo();
        for (const HashMap<uint32_t, RHIShaderSpecializationValue>::value_type& constant : constants)
        {
            info.SetSpecialization(constant.first, constant.second);
        }
        specialized = RHIResourcePtr<RHIShader>::Adopt(rhi.CreateShader(info));
        shader      = specialized.Get();
    }
    return shader != nullptr ? rhi.CreatePipeline(RHIGfxPipelineCreateInfo{shader, states, layout}) : nullptr;
}
} // namespace

PipelineCache::PipelineCache(DynamicRHI& rhi, std::function<void(RHIPipeline*)> deferDestroy) :
    m_rhi(rhi),
    m_runtime(rhi.GetRuntime()),
    m_deferDestroy(std::move(deferDestroy)),
    m_pipelineCache(kPipelineCacheCapacity, [this](const PipelineKey&, Entry& entry) {
        ++m_pipelineMetrics.evictions;
        m_deferDestroy(entry.pipeline);
    })
{
    m_trace = rhi.GetDeviceDesc().PipelineTracing();
    ZEN_VERIFY_MSG(m_deferDestroy, "The context must retire evicted pipelines");
}

PipelineCache::~PipelineCache()
{
    for (const ResidentCache::value_type& entry : m_pipelineCache)
    {
        m_rhi.DestroyPipeline(entry.second.pipeline);
    }
}

void PipelineCache::Invalidate(const RHIShader* shader)
{
    if (!shader || shader->GetRuntime() == &m_runtime)
    {
        // The shader may be borrowed from the last pipeline retired below.
        const std::optional<uint64_t> shaderId = shader ? std::optional<uint64_t>(shader->GetStableId()) : std::nullopt;
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
        EraseRequests(m_pending, shaderId);
#endif
        EraseRequests(m_failedPipelines, shaderId);
        ++m_pipelineMetrics.invalidations;
        for (auto it = m_pipelineCache.begin(); it != m_pipelineCache.end();)
        {
            if (!shaderId || it->first.shaderId == *shaderId)
            {
                RHIPipeline* pipeline = it->second.pipeline;
                it                    = m_pipelineCache.erase(it);
                ++m_pipelineMetrics.invalidatedEntries;
                m_deferDestroy(pipeline);
            }
            else
            {
                ++it;
            }
        }
    }
}

PipelineCache::PipelineKey::PipelineKey(const RHIShader& shader, RHIPipelineType type) : shaderId(shader.GetStableId())
{
    util::HashCombine(hash, shaderId);
    AddWord(ToUnderlying(type));
}

void PipelineCache::PipelineKey::AddWord(uint32_t value)
{
    words.push_back(value);
    util::HashCombine(hash, value);
}

template <typename T> void PipelineCache::PipelineKey::Field(T value)
{
    if constexpr (std::is_same_v<T, float>)
    {
        AddWord(std::bit_cast<uint32_t>(value));
    }
    else if constexpr (std::is_same_v<T, uint64_t> || std::is_same_v<T, RHIFlags<RHIColorComponent>>)
    {
        AddWord(uint32_t(value));
        AddWord(uint32_t(uint64_t(value) >> 32));
    }
    else if constexpr (requires { value.to_ulong(); })
    {
        static_assert(T{}.size() <= 32);
        AddWord(uint32_t(value.to_ulong()));
    }
    else
    {
        static_assert(sizeof(T) <= 4);
        AddWord(uint32_t(value));
    }
}

void PipelineCache::PipelineKey::Field(const RHIRenderTarget& target)
{
    Field(target.format);
    Field(target.numSamples);
    Field(uint64_t(target.GetAspects()));
}

PipelineCache::PipelineKey PipelineCache::MakePipelineKey(const RHIRayTracingPipelineCreateInfo& info)
{
    PipelineKey key(*info.pShader, RHIPipelineType::eRayTracing);
    key.Field(info.maxRecursionDepth);
    key.Field(uint64_t(info.groups.size()));
    for (const RHIRayTracingShaderGroup& group : info.groups)
    {
        pipeline::RayGroupFields(key, group);
    }
    return key;
}

PipelineCache::PipelineKey PipelineCache::MakePipelineKey(RHIShader*                  shader,
                                                          const RHIGfxPipelineStates* states,
                                                          const RHIRenderingLayout*   layout,
                                                          const Specializations&      constants)
{
    const SortedConstants sorted = SortConstants(constants);
    return MakeGraphicsKey(*shader, *states, *layout, sorted);
}

PipelineCache::PipelineKey PipelineCache::MakeGraphicsKey(const RHIShader&                                     shader,
                                                          const RHIGfxPipelineStates&                          states,
                                                          const RHIRenderingLayout&                            layout,
                                                          std::span<const RHIShaderCreateInfo::Specialization> sorted)
{
    PipelineKey key(shader, RHIPipelineType::eGraphics);
    key.validForWarmup = pipeline::GraphicsFields(key, states, layout);
    key.Field(uint64_t(sorted.size()));
    for (const RHIShaderCreateInfo::Specialization& constant : sorted)
    {
        pipeline::SpecializationFields(key, constant);
    }
    return key;
}

RHIPipeline* PipelineCache::GetOrCreateGfxPipeline(const RHIGfxPipelineStates& states,
                                                   RHIShader*                  shader,
                                                   const RHIRenderingLayout*   layout,
                                                   const Specializations&      constants,
                                                   bool                        timed,
                                                   Request                     request)
{
    RHIPipeline* pipeline = nullptr;
    if (ValidGraphicsLayout(states, layout, m_runtime))
    {
        pipeline = GetOrCreate(
            shader, timed, request, [&] { return MakePipelineKey(shader, &states, layout, constants); },
            [&] { return CreateGraphicsPipeline(m_rhi, shader, states, layout, constants); });
    }
    return pipeline;
}

RHIPipeline* PipelineCache::GetOrCreateComputePipeline(RHIShader* shader, bool timed, Request request)
{
    return GetOrCreate(
        shader, timed, request, [shader] { return PipelineKey(*shader, RHIPipelineType::eCompute); },
        [this, shader] { return m_rhi.CreatePipeline(RHIComputePipelineCreateInfo{shader}); });
}

RHIPipeline* PipelineCache::GetOrCreateRayTracingPipeline(const RHIRayTracingPipelineCreateInfo& info,
                                                          bool                                   timed,
                                                          Request                                request)
{
    return GetOrCreate(
        info.pShader, timed, request, [&info] { return MakePipelineKey(info); },
        [this, &info] { return m_rhi.CreatePipeline(info); });
}

template <typename MakeKey, typename Create>
RHIPipeline* PipelineCache::GetOrCreate(RHIShader* shader, bool timed, Request request, MakeKey makeKey, Create create)
{
    RHIPipeline* result = nullptr;
    if (shader != nullptr && shader->GetRuntime() == &m_runtime)
    {
        ++m_pipelineMetrics.requests;
        m_pipelineMetrics.timedRequests += timed;
        ScopedMetricsTimer keyTimer(timed, m_pipelineMetrics.keyCPUUs);
        PipelineKey        key = makeKey();
        keyTimer.Stop();

        ScopedMetricsTimer      lookupTimer(timed, m_pipelineMetrics.lookupCPUUs);
        ResidentCache::iterator it = m_pipelineCache.find(key);
        lookupTimer.Stop();
        const bool    hit    = it != m_pipelineCache.end();
        const char*   source = hit ? "live_hit" : "demand";
        const int64_t start  = m_trace && !hit ? TraceTime() : 0;
        if (hit)
        {
            ++m_pipelineMetrics.hits;
        }
        else
        {
            ++m_pipelineMetrics.misses;
            RHIPipeline* created       = nullptr;
            bool         allowCreation = true;
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
            if (!m_pending.empty())
            {
                const auto pending = m_pending.find(key);
                if (pending != m_pending.end())
                {
                    source = "pending_join";
                    ScopedMetricsTimer          joinTimer(timed, m_pipelineMetrics.creationCPUUs);
                    RHIResourcePtr<RHIPipeline> ready;
                    const RHIWaitResult         joined = Resolve(pending, ready, true);
                    created                            = ready.Detach();
                    // A failed optional job is never a negative cache entry for live work.
                    allowCreation = joined.outcome == RHIWaitOutcome::eFailed && !m_rhi.AreSubmissionsBlocked();
                }
            }
#endif
            const FailureCache::iterator failure = m_failedPipelines.find(key);
            if (allowCreation && (failure == m_failedPipelines.end() || m_frameNumber >= failure->second.retryFrame))
            {
                ScopedMetricsTimer creationTimer(timed, m_pipelineMetrics.creationCPUUs);
                created = create();
                if (!created && request == Request::eLive)
                {
                    // A failed optional import must never delay required work.
                    RecordPipelineFailure(key);
                }
            }
            if (created)
            {
                it = Publish(std::move(key), created);
            }
            else
            {
                ++m_pipelineMetrics.failures;
            }
        }

        if (it != m_pipelineCache.end())
        {
            result = it->second.pipeline;
            if (request == Request::eLive)
            {
                if (m_trace && !it->second.used)
                {
                    const int64_t now = TraceTime();
                    ZEN_LOG_INFO("Pipeline first_use key={} program={} type={} source={} wait_us={} us={}",
                                 TraceKey(it->first, *shader), shader->GetName(), it->first.words[0], source,
                                 hit ? 0 : now - start, now);
                }
                it->second.used = true;
            }
            CollectOnce(it, *shader);
        }
    }
    return result;
}

PipelineCache::ResidentCache::iterator PipelineCache::Publish(PipelineKey&& key, RHIPipeline* pipeline)
{
    ++m_pipelineMetrics.creations;
    m_failedPipelines.erase(key);
    return m_pipelineCache.try_emplace(std::move(key), Entry{pipeline}).first;
}

void PipelineCache::CollectOnce(ResidentCache::iterator it, const RHIShader& shader)
{
    if (m_collecting && it->first.validForWarmup && !it->second.collected)
    {
        Collect(it->first, shader);
        it->second.collected = true;
    }
}

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
RHIWaitResult PipelineCache::Resolve(PendingCache::iterator pending, RHIResourcePtr<RHIPipeline>& output, bool wait)
{
    RHIPipelineTiming   timing;
    const RHIWaitResult result = pending->second.Take(output, wait, &timing);
    if (m_trace && result.outcome != RHIWaitOutcome::eIncomplete)
    {
        ZEN_LOG_INFO("Pipeline terminal live_key={} queue_us={} creation_us={} error={} us={}", pending->first.hash,
                     timing.queueUs, timing.creationUs, int(result.error.code), TraceTime());
    }
    if (result.outcome != RHIWaitOutcome::eIncomplete)
    {
        m_pending.erase(pending);
    }
    return result;
}

PipelinePreparationResult PipelineCache::PollPreparation(PendingCache::iterator pending,
                                                         PipelineKey&&          key,
                                                         const RHIShader&       shader)
{
    PipelinePreparationResult   result;
    RHIResourcePtr<RHIPipeline> output;
    const RHIWaitResult         ready = Resolve(pending, output, false);
    if (ready)
    {
        Publish(std::move(key), output.Detach());
        result.status = PipelinePreparationStatus::eReady;
    }
    else if (ready.outcome == RHIWaitOutcome::eIncomplete)
    {
        result.status = PipelinePreparationStatus::ePending;
    }
    else
    {
        ++m_pipelineMetrics.failures;
        result.error = ready.error;
    }
    return result;
}

template <class Queue> PipelinePreparationResult PipelineCache::Prepare(PipelineKey&& key, const RHIShader& shader, Queue queue)
{
    PipelinePreparationResult result;
    const auto                resident = m_pipelineCache.find(key);
    if (m_rhi.AreSubmissionsBlocked())
    {
        result.error = m_rhi.GetTerminalError();
    }
    else if (resident != m_pipelineCache.end())
    {
        ++m_pipelineMetrics.requests;
        ++m_pipelineMetrics.hits;
        if (m_trace)
        {
            ZEN_LOG_INFO("Pipeline live_hit live_key={} program={}", key.hash, shader.GetName());
        }
        result.status = PipelinePreparationStatus::eReady;
    }
    else
    {
        auto pending = m_pending.find(key);
        if (pending == m_pending.end() && m_pending.size() < m_pending.capacity())
        {
            RHIPipelineTicket           ticket;
            const RHIJobAdmissionResult admission = queue(ticket);
            if (m_trace)
            {
                std::string fields;
                if (key.words[0] == uint32_t(RHIPipelineType::eGraphics))
                {
                    for (uint32_t word : key.words)
                    {
                        fields += fmt::format("{:08x}", word);
                    }
                }
                ZEN_LOG_INFO("Pipeline admission key={} live_key={} program={} type={} outcome={} us={} graphics_fields={}",
                             TraceKey(key, shader), key.hash, shader.GetName(), key.words[0], int(admission.admission),
                             TraceTime(), fields);
            }
            if (admission)
            {
                ++m_pipelineMetrics.requests;
                ++m_pipelineMetrics.misses;
                pending = m_pending.try_emplace(key, std::move(ticket)).first;
            }
            else if (admission.admission != RHIJobAdmission::eQueueFull)
            {
                result.error = admission.error;
            }
        }
        if (pending != m_pending.end())
        {
            result = PollPreparation(pending, std::move(key), shader);
        }
        else if (!result.error.IsFailure())
        {
            result.status = PipelinePreparationStatus::eBusy;
        }
    }
    return result;
}

PipelinePreparationResult PipelineCache::TryPreparePipeline(RHICommandListExecutor&             executor,
                                                            const RHIComputePipelineCreateInfo& info)
{
    PipelinePreparationResult result{
        PipelinePreparationStatus::eFailed,
        MakeRHIError(RHIErrorCode::eInvalidArgument, "Compute pipeline preparation", __FILE__, __LINE__)};
    if (&executor == &m_rhi && info.pShader && info.pShader->GetRuntime() == &m_runtime)
    {
        result = Prepare(PipelineKey(*info.pShader, RHIPipelineType::eCompute), *info.pShader,
                         [&](RHIPipelineTicket& ticket) { return executor.TryCreatePipeline(info, ticket); });
    }
    return result;
}

PipelinePreparationResult PipelineCache::TryPreparePipeline(RHICommandListExecutor&                executor,
                                                            const RHIRayTracingPipelineCreateInfo& info)
{
    PipelinePreparationResult result{
        PipelinePreparationStatus::eFailed,
        MakeRHIError(RHIErrorCode::eInvalidArgument, "Ray tracing pipeline preparation", __FILE__, __LINE__)};
    if (&executor == &m_rhi && info.pShader && info.pShader->GetRuntime() == &m_runtime)
    {
        result = Prepare(MakePipelineKey(info), *info.pShader,
                         [&](RHIPipelineTicket& ticket) { return executor.TryCreatePipeline(info, ticket); });
    }
    return result;
}

PipelinePreparationResult PipelineCache::TryPreparePipeline(RHICommandListExecutor&         executor,
                                                            const RHIGfxPipelineCreateInfo& info,
                                                            const Specializations&          constants)
{
    PipelinePreparationResult result{
        PipelinePreparationStatus::eFailed,
        MakeRHIError(RHIErrorCode::eInvalidArgument, "Graphics pipeline preparation", __FILE__, __LINE__)};
    if (&executor == &m_rhi && info.pShader && info.pShader->GetRuntime() == &m_runtime
        && ValidGraphicsLayout(info.states, info.pRenderingLayout, m_runtime))
    {
        const SortedConstants sorted = SortConstants(constants);
        result = Prepare(MakeGraphicsKey(*info.pShader, info.states, *info.pRenderingLayout, sorted), *info.pShader,
                         [&](RHIPipelineTicket& ticket) { return executor.TryCreatePipeline(info, ticket, sorted); });
    }
    return result;
}
#endif

void PipelineCache::RecordPipelineFailure(const PipelineKey& key)
{
    PipelineFailure& failure = m_failedPipelines[key];
    // Permit an immediate retry, then double the frame delay up to 256 frames.
    const uint64_t delay = failure.consecutive == 0 ? 0 : uint64_t(1) << failure.consecutive;
    failure.consecutive  = std::min(failure.consecutive + 1, kMaxPipelineRetryShift);
    failure.retryFrame   = m_frameNumber + std::min(delay, UINT64_MAX - m_frameNumber);
}
} // namespace zen::rc
