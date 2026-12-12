#include "PipelineCache.h"
#include "PipelineFields.h"
#include "ZenFoundation/Utils/MetricsLogger.h"
#include "ZenRHI/DynamicRHI.h"
#include <algorithm>
#include <bit>

namespace zen::rc
{
namespace
{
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
    ZEN_VERIFY_MSG(m_deferDestroy, "The context must retire evicted pipelines");
}

PipelineCache::~PipelineCache()
{
    for (const ResidentCache::value_type& entry : m_pipelineCache)
    {
        m_rhi.DestroyPipeline(entry.second.pipeline);
    }
}

void PipelineCache::Invalidate()
{
    ++m_pipelineMetrics.invalidations;
    m_pipelineMetrics.invalidatedEntries += m_pipelineCache.size();
    for (const ResidentCache::value_type& entry : m_pipelineCache)
    {
        m_deferDestroy(entry.second.pipeline);
    }
    m_pipelineCache.clear();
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
    PipelineKey key(*shader, RHIPipelineType::eGraphics);
    pipeline::GraphicsFields(key, *states, *layout);
    SmallVector<RHIShaderCreateInfo::Specialization, 8> sorted;
    sorted.reserve(constants.size());
    for (const Specializations::value_type& item : constants)
    {
        sorted.emplace_back(item.first, item.second);
    }
    std::sort(sorted.begin(), sorted.end());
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
    if (layout != nullptr
        && (layout->numColorRenderTargets > MAX_NUM_COLOR_ATTACHMENTS
            || states.colorBlendState.attachmentIdx > MAX_NUM_COLOR_ATTACHMENTS))
    {
        ZEN_LOG_ERROR("Pipeline cache attachment count exceeds the supported limit");
    }
    else if (layout != nullptr)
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
        if (it != m_pipelineCache.end())
        {
            ++m_pipelineMetrics.hits;
        }
        else
        {
            ++m_pipelineMetrics.misses;
            const FailureCache::iterator failure = m_failedPipelines.find(key);
            if (failure == m_failedPipelines.end() || m_frameNumber >= failure->second.retryFrame)
            {
                ScopedMetricsTimer creationTimer(timed, m_pipelineMetrics.creationCPUUs);
                RHIPipeline*       created = create();
                if (created != nullptr)
                {
                    ++m_pipelineMetrics.creations;
                    creationTimer.Stop();
                    m_failedPipelines.erase(key);
                    it = m_pipelineCache.try_emplace(std::move(key), Entry{created}).first;
                }
                else if (request == Request::eLive)
                {
                    // A failed optional import must never delay required work.
                    RecordPipelineFailure(key);
                }
            }
            if (it == m_pipelineCache.end())
            {
                ++m_pipelineMetrics.failures;
            }
        }

        if (it != m_pipelineCache.end())
        {
            result = it->second.pipeline;
            if (m_collecting && !it->second.collected)
            {
                Collect(it->first, *shader);
                it->second.collected = true;
            }
        }
    }
    return result;
}

void PipelineCache::RecordPipelineFailure(const PipelineKey& key)
{
    PipelineFailure& failure = m_failedPipelines[key];
    // Permit an immediate retry, then double the frame delay up to 256 frames.
    const uint64_t delay = failure.consecutive == 0 ? 0 : uint64_t(1) << failure.consecutive;
    failure.consecutive  = std::min(failure.consecutive + 1, kMaxPipelineRetryShift);
    failure.retryFrame   = m_frameNumber + std::min(delay, UINT64_MAX - m_frameNumber);
}
} // namespace zen::rc
