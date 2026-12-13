#pragma once
#include "ZenRender/Features/SceneCulling.h"
#include "ZenRender/Features/RendererUtils.h"
#include "ZenRender/Features/GI/HybridGIRenderer.h"

namespace zen::rc
{
// One candidate's draw and its path-specific data, so reordering cannot separate them.
struct GBufferDrawItem
{
    SceneMeshDraw      draw;
    HybridReceiverDraw receiver; // Direct hybrid draws only.
    sg::AABB           bounds;   // Indirect draws only.
};

struct GBufferDrawGroup
{
    NameID                      shader;
    RHIPolygonCullMode          cullMode{RHIPolygonCullMode::eDisabled};
    HeapVector<GBufferDrawItem> items;
    uint32_t                    pipelineVariant{0};
};

using GBufferDrawGroups = HeapVector<GBufferDrawGroup>;

// Opaque before masked, with separate two-sided, mirrored and ordinary pipelines.
GBufferDrawGroups GroupGBufferDraws(const SceneResources&   scene,
                                    const HybridGIRenderer* hybrid,
                                    bool                    preserveDrawOrder,
                                    bool                    indirect = false);

SceneCullingResult CullGBufferDraws(RenderDevice&           device,
                                    SceneCullingDrawCache&  cache,
                                    RenderGraph&            graph,
                                    const SceneResources&   scene,
                                    const HybridGIRenderer* hybrid,
                                    bool                    preserveDrawOrder,
                                    RDGBuffer&              arguments);
} // namespace zen::rc
