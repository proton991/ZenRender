#pragma once
#include "SceneInputs.h"
#include "ZenRender/Features/GBuffer.h"

namespace zen::rc
{
// Without a forward target, deferred lighting writes the view directly.
// Otherwise the linear background and depth are ready for ordered forward draws.
struct LightingPath
{
    LightingSources sources;
    RDGTexture      forward;
    RDGTexture      visibility;
    bool            deferredOpaque{false};
    bool            prefilled{false};
    bool            capture{false};
};

inline constexpr DataFormat kForwardColorFormat = DataFormat::eR16G16B16A16SFloat;
RDGTextureDesc              ForwardColorDescription(const RenderView& view, NameID name);

struct LightingFeature final : RenderFeature
{
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;

    static bool         UsesForwardTarget(const DeferredLightingRenderer& state, const SceneResources& scene);
    static LightingPath Shade(RenderGraph&              graph,
                              DeferredLightingRenderer& state,
                              const SceneResources&     scene,
                              const RenderView&         view,
                              const GBufferTextures&    surfaces,
                              const LightingSources&    sources,
                              RDGTexture                color,
                              bool                      skyVisible    = true,
                              std::optional<bool>       forwardTarget = std::nullopt);

private:
    static RDGTexture BuildLightVisibility(RenderGraph&                    graph,
                                           const DeferredLightingRenderer& state,
                                           const SceneResources&           scene,
                                           const RenderView&               view,
                                           const LightingSources&          sources,
                                           const GBufferTextures&          surfaces);
    static void       AddLightingPass(RenderGraph&                    graph,
                                      const DeferredLightingRenderer& state,
                                      const SceneResources&           scene,
                                      const RenderView&               view,
                                      const GBufferTextures&          surfaces,
                                      RDGTexture                      color,
                                      const LightingPath&             path,
                                      bool                            captureValid,
                                      bool                            exportVisibility);

    LightingPath m_path;
};
} // namespace zen::rc
