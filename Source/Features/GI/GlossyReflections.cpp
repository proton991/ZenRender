#include "ZenRender/Scene/Math.h"
#include "ZenFoundation/Utils/Errors.h"
#include "ZenRender/Features/GI/GlossyReflections.h"
#include "ZenRender/Features/GI/HybridGIRenderer.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Scene/SceneResources.h"
#include "ZenRender/Features/Shared/ScreenProbeGI.h"

namespace zen::rc
{
GlossyReflections::GlossyReflections(RenderDevice* device) : m_device(device) {}
GlossyReflections::~GlossyReflections()
{
    Destroy();
}
void GlossyReflections::Destroy()
{
    for (uint32_t side = 0; side < 2; ++side)
    {
        m_device->DestroyBuffer(m_history[side]);
        m_history[side]             = nullptr;
        m_residualEnvironment[side] = false;
        m_stationaryFrames[side]    = 0;
    }
    m_extent   = glm::uvec2(0);
    m_valid    = false;
    m_recorded = false;
}
uint64_t GlossyReflections::GetHistoryBytes() const
{
    return uint64_t(m_extent.x) * m_extent.y * 80u * 2u;
}
bool GlossyReflections::Prepare(glm::uvec2 extent)
{
    constexpr uint32_t spacing = ZEN_GLOSSY_RECEIVER_SPACING;
    const glm::uvec2   grid    = (extent + glm::uvec2(spacing - 1u)) / spacing;
    bool               ready   = true;
    if (m_extent != grid)
    {
        Destroy();
        const uint64_t bytes = uint64_t(grid.x) * grid.y * 80u;
        ready                = bytes != 0 && bytes <= m_device->GetGPUInfo().maxStorageBufferRange;
        for (uint32_t side = 0; side < 2 && ready; ++side)
        {
            m_history[side] = m_device->CreateStorageBuffer(uint32_t(bytes), nullptr, "GlossyHistory");
            ready           = m_history[side] != nullptr;
        }
        if (ready)
        {
            m_extent = grid;
        }
        else
        {
            Destroy();
            ZEN_LOG_ERROR("Unable to allocate glossy reflection history for {}x{}", extent.x, extent.y);
        }
    }
    return ready;
}
void GlossyReflections::BindInitialization(RDGComputePassDesc& clear) const
{
    // GlossyTemporal completely defines the current side, including empty lattice cells.
    // Only its read-only binding needs defined contents on the first dispatch.
    clear.BindStorageBuffer("GlossyPrevious", m_history[1u - m_current], RDGContentGuarantee::eFullWrite);
}

void GlossyReflections::OnRenderGraphExecuted(RenderFrameResult result)
{
    if (m_recorded && result == RenderFrameResult::eSubmitted)
    {
        m_valid   = true;
        m_current = 1u - m_current;
    }
    else if (result != RenderFrameResult::eSubmitted && result != RenderFrameResult::eDeclined)
    {
        Destroy();
    }
    m_recorded = false;
}
} // namespace zen::rc
