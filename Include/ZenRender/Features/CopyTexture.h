#pragma once

#include "ZenRender/Renderer/Renderer.h"

namespace zen::rc::features
{
// Copy a whole single-mip color image. The caller owns the open graph and the target.
RDGTexture AddCopyTexturePass(RenderGraph& graph, RDGTexture source, RHITexture* target, NameID instance = {});

// TextureInput(image) -> color. CopyTexture(source, target) -> color.
// image and target are host RHIResourcePtr<RHITexture> values. source and color are logical textures.
class TextureInput final : public RenderFeature
{
public:
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;
};

class CopyTexture final : public RenderFeature
{
public:
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;
};

bool RegisterTextureInput(RenderFeatureRegistry& registry);
bool RegisterCopyTexture(RenderFeatureRegistry& registry);
} // namespace zen::rc::features
