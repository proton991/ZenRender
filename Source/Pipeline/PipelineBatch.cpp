#include "ZenRender/Pipeline/PipelineBatch.h"
#include "PipelineCache.h"
#include "ZenRender/RDG/RDGContext.h"
#include "ZenRHI/RHIDeviceDesc.h"
#include <algorithm>
#include <chrono>
#include <utility>

namespace zen::rc
{
using Status = PipelinePreparationStatus;
using Clock  = std::chrono::steady_clock;

struct PipelineBatch::Impl
{
    struct Item
    {
        PipelineCache::PipelineKey                      key;
        RHIResourcePtr<RHIShader>                       shader;
        RHIGfxPipelineStates                            states;
        RHIRenderingLayout                              layout;
        HashMap<uint32_t, RHIShaderSpecializationValue> constants;
        RHIRayTracingPipelineCreateInfo                 rays;
        uint32_t                                        rank{};
        bool                                            required{};
        bool                                            stock{};
        Status                                          status{Status::eBusy};
        Clock::time_point                               started{};
        RHIError                                        error{};

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
        PipelinePreparationResult Prepare(RDGContext& context) const
        {
            PipelinePreparationResult result;
            if (rays.pShader)
            {
                result = context.TryPreparePipeline(rays);
            }
            else if (key.words[0] == uint32_t(RHIPipelineType::eGraphics))
            {
                result = context.TryPreparePipeline({shader.Get(), states, &layout}, constants);
            }
            else
            {
                result = context.TryPreparePipeline(RHIComputePipelineCreateInfo{shader.Get()});
            }
            return result;
        }
#endif
    };

    Item& Insert(PipelineCache::PipelineKey key, RHIShader* shader, bool required)
    {
        auto it = std::find_if(items.begin(), items.end(),
                               [&key](const Item& item) { return item.key.hash == key.hash && item.key == key; });
        if (it == items.end())
        {
            items.push_back({std::move(key), RHIResourcePtr<RHIShader>(shader)});
            it = items.end() - 1;
        }
        it->required |= required;
        it->stock    |= addingStock;
        return *it;
    }

    HeapVector<Item> items;
    bool             addingStock{};
    bool             firstPoll{true};
};

PipelineBatch::PipelineBatch() : m_impl(std::make_unique<Impl>()) {}
PipelineBatch::~PipelineBatch() = default;

void PipelineBatch::MarkStock()
{
    m_impl->addingStock = true;
}

void PipelineBatch::Add(RHIShader& shader, bool required)
{
    m_impl->Insert(PipelineCache::PipelineKey(shader, RHIPipelineType::eCompute), &shader, required);
}

void PipelineBatch::Add(const RHIGfxPipelineCreateInfo&                        info,
                        const HashMap<uint32_t, RHIShaderSpecializationValue>& constants,
                        bool                                                   required)
{
    if (info.pShader && info.pRenderingLayout && info.pRenderingLayout->numColorRenderTargets <= MAX_NUM_COLOR_ATTACHMENTS
        && info.states.colorBlendState.attachmentIdx <= MAX_NUM_COLOR_ATTACHMENTS)
    {
        RHIRenderingLayout layout = *info.pRenderingLayout;
        // Graph attachment views are never part of a recipe. A narrowed
        // aspect would require a real view, so leave it to demand creation.
        bool portable = true;
        for (uint32_t i = 0; i < layout.GetTotalNumRenderTargets(); ++i)
        {
            RHIRenderTarget& target =
                i < layout.numColorRenderTargets ? layout.colorRenderTargets[i] : layout.depthStencilRenderTarget;
            portable        &= !target.pTextureView;
            target.pTexture  = nullptr;
        }
        if (portable)
        {
            Impl::Item& item = m_impl->Insert(PipelineCache::MakePipelineKey(info.pShader, &info.states, &layout, constants),
                                              info.pShader, required);
            item.states      = info.states;
            item.layout      = layout;
            item.constants   = constants;
        }
    }
}

void PipelineBatch::Add(const RHIRayTracingPipelineCreateInfo& info)
{
    if (info.pShader)
    {
        m_impl->Insert(PipelineCache::MakePipelineKey(info), info.pShader, true).rays = info;
    }
}

void PipelineBatch::Prioritize(Rank rank)
{
    for (Impl::Item& item : m_impl->items)
    {
        item.rank = rank ? rank(item.shader->GetName()) : 0;
    }
    if (!m_impl->items.empty())
    {
        std::stable_sort(m_impl->items.begin(), m_impl->items.end(), [](const Impl::Item& a, const Impl::Item& b) {
            const bool stockFirst = !a.required && a.stock != b.stock;
            return a.required != b.required ? a.required : stockFirst ? a.stock : a.rank < b.rank;
        });
        // Leave room for demand outside the collected view (UI, uploads and capture).
        // A full portable database must not evict the view it is meant to accelerate.
        while (m_impl->items.size() > PipelineCache::kPipelineCacheCapacity - PipelineCache::kPendingCapacity
               && !m_impl->items.back().required && !m_impl->items.back().stock)
        {
            m_impl->items.pop_back();
        }
    }
}

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
size_t PipelineBatch::Cancel(RDGContext& context)
{
    size_t cancelled = 0;
    for (const Impl::Item& item : m_impl->items)
    {
        if (item.status == Status::ePending && context.m_pipelines)
        {
            cancelled += context.m_pipelines->m_pending.erase(item.key);
        }
    }
    m_impl->items.clear();
    m_impl->addingStock = false;
    m_impl->firstPoll   = true;
    return cancelled;
}

PipelineProgress PipelineBatch::Poll(RDGContext& context, size_t backgroundLimit, size_t admissionLimit)
{
    PipelineProgress  progress;
    Clock::time_point oldest = Clock::time_point::max();
    size_t            active = 0;
    // Ray tracing and specialization still run on the presentation queue.
    // Allow a UI frame before and between these potentially costly requests.
    bool orderedAllowed = !std::exchange(m_impl->firstPoll, false);
    for (const Impl::Item& item : m_impl->items)
    {
        if (item.status == Status::ePending)
        {
            ++active;
            orderedAllowed &= !item.rays.pShader && item.constants.empty();
        }
    }
    for (Impl::Item& item : m_impl->items)
    {
        const bool queued  = item.status == Status::ePending;
        const bool ordered = item.rays.pShader || !item.constants.empty();
        if (queued
            || (item.status == Status::eBusy && admissionLimit && (!ordered || orderedAllowed)
                && (item.required || active < backgroundLimit)))
        {
            if (!queued)
            {
                orderedAllowed &= !ordered;
                item.started    = Clock::now();
                --admissionLimit;
            }
            const PipelinePreparationResult result  = item.Prepare(context);
            item.status                             = result.status;
            item.error                              = result.error;
            active                                 -= queued;
            active                                 += item.status == Status::ePending;
            if (item.status == Status::eBusy)
            {
                admissionLimit = 0;
            }
            if (item.status == Status::eFailed)
            {
                ZEN_LOG_ERROR("Pipeline '{}' failed: {} ({})", item.shader->GetName(),
                              RHIErrorText(item.error.operation, "preparation"), item.error.nativeCode);
            }
            if (!queued && item.status != Status::eBusy && context.m_pipelines && context.m_pipelines->m_trace)
            {
                ZEN_LOG_INFO("Pipeline scheduled live_key={} priority={} stock={}", item.key.hash,
                             item.required ? "view" : "background", item.stock);
            }
        }
        const bool ready = item.status == Status::eReady;
        ++progress.total;
        progress.ready         += ready;
        progress.required      += item.required;
        progress.requiredReady += item.required && ready;
        progress.stock         += item.stock;
        progress.stockReady    += item.stock && ready;
        progress.pending       += item.status == Status::ePending;
        if (item.status == Status::ePending && item.started < oldest)
        {
            oldest           = item.started;
            progress.slowest = item.shader->GetName();
        }
        if (item.status == Status::eFailed)
        {
            ++progress.failed;
            progress.error =
                fmt::format("{}: {}", item.shader->GetName(), RHIErrorText(item.error.operation, "creation failed"));
        }
    }
    return progress;
}
#endif
} // namespace zen::rc
