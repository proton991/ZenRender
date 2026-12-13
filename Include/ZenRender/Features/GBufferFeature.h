#pragma once
#include "SceneInputs.h"
#include "ZenRender/Features/GBuffer.h"

namespace zen::rc
{
struct GBufferDraws;

struct GBufferFeature final : RenderFeature
{
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;

    static GBufferTextures        Draw(RenderGraph&              graph,
                                       DeferredLightingRenderer& state,
                                       const SceneResources&     scene,
                                       const RenderView&         view,
                                       const GBufferDraws&       draws);
    static DebugOutputDescription BuildDebugView(RenderGraph&                    graph,
                                                 RDGTexture                      color,
                                                 const DeferredLightingRenderer& state,
                                                 const SceneResources&           scene,
                                                 const RenderView&               view,
                                                 const DebugSelection&           selection,
                                                 const GBufferTextures&          surfaces);

private:
    GBufferTextures m_surfaces;
};
} // namespace zen::rc
