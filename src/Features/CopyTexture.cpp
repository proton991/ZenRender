#include "ZenRender/Features/CopyTexture.h"
#include "ColorTarget.h"

namespace zen::rc::features
{
namespace
{
class TextureInput final : public RenderFeature
{
public:
    bool Build(RenderBuild& build) override
    {
        const Image* image = build.Input<Image>("image");
        return image && *image && build.Output("color", build.Graph().GetResourceManager()->ImportTexture(image->Get()));
    }
};

class CopyTexture final : public RenderFeature
{
public:
    bool Build(RenderBuild& build) override
    {
        const Image* target = build.Input<Image>("target");
        RDGTexture   color;
        if (target && *target)
        {
            color = AddCopyTexturePass(build.Graph(), build.Texture("source"), target->Get(), build.Instance());
        }
        return color && build.Output("color", color);
    }
};
} // namespace

RDGTexture AddCopyTexturePass(RenderGraph& graph, RDGTexture source, RHITexture* target, NameID instance)
{
    RDGResourceManager& resources = *graph.GetResourceManager();
    RDGTexture          color;
    RDGTextureDesc      desc;
    RDGResourceInfo     info;
    if (target && source && resources.GetTextureDesc(source, desc) && resources.GetResourceInfo(source, info)
        && info.physicalStableId != target->GetStableId()
        && SupportsColorTarget(target->GetBaseInfo(), RHITextureUsageFlagBits::eTransferDst))
    {
        const TextureFormat& format = desc.texFormat;
        if (desc.usageFlags.HasFlag(RHITextureUsageFlagBits::eTransferSrc) && format.dimension == TextureDimension::e2D
            && format.format == target->GetFormat() && format.width == target->GetWidth()
            && format.height == target->GetHeight() && format.depth == 1 && format.arrayLayers == 1 && format.mipmaps == 1
            && format.sampleCount == SampleCount::e1)
        {
            const RDGTexture imported = resources.ImportTexture(target, RDGImportContents::eUndefined);
            color                     = imported ? resources.CreateVersion(imported) : RDGTexture{};
            if (color)
            {
                RHITextureCopyRegion region{};
                region.size = {format.width, format.height, 1};
                region.srcSubresources.aspect.SetFlag(RHITextureAspectFlagBits::eColor);
                region.dstSubresources.aspect.SetFlag(RHITextureAspectFlagBits::eColor);
                graph.AddTransferPass("CopyTexture")
                    .SetInstanceLabel(instance)
                    .CopyTexture(source, color, MakeVecView(&region, 1));
            }
        }
    }
    return graph.GetResult() ? color : RDGTexture{};
}

bool RegisterTextureInput(RenderFeatureRegistry& registry)
{
    return registry.Register({"TextureInput",
                              {RenderPort::Host<Image>("image")},
                              {RenderPort::Texture("color")},
                              {},
                              {},
                              [](std::span<const RenderParameter>) { return MakeUnique<TextureInput>(); }});
}

bool RegisterCopyTexture(RenderFeatureRegistry& registry)
{
    return registry.Register({"CopyTexture",
                              {RenderPort::Texture("source"), RenderPort::Host<Image>("target")},
                              {RenderPort::Texture("color")},
                              {},
                              {},
                              [](std::span<const RenderParameter>) { return MakeUnique<CopyTexture>(); }});
}
} // namespace zen::rc::features
