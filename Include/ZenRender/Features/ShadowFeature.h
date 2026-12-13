#pragma once
#include "SceneInputs.h"

namespace zen::rc
{
struct SceneMeshDraw;

struct ShadowFeature final : RenderFeature
{
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;

    static void                   Draw(RenderGraph& graph, SceneShadowRenderer& maps, const SceneResources& scene);
    static DebugOutputDescription BuildDebugView(RenderGraph&               graph,
                                                 RDGTexture                 color,
                                                 const SceneShadowRenderer& maps,
                                                 const SceneResources&      scene,
                                                 const RenderView&          view,
                                                 const DebugSelection&      selection);

private:
    static void DrawFace(RenderGraph&                     graph,
                         const SceneShadowRenderer&       maps,
                         const SceneResources&            scene,
                         uint32_t                         layer,
                         const HeapVector<SceneMeshDraw>& sceneDraws);

    SceneShadowRenderer* m_maps{nullptr};
};
} // namespace zen::rc
