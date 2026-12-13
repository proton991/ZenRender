#pragma once
#include <ZenRender/Renderer/Renderer.h>

namespace example
{
class ClearTarget final : public zen::rc::RenderFeature
{
public:
    static zen::rc::RenderFeatureType Type()
    {
        using namespace zen;
        using namespace zen::rc;
        return {"ClearTarget",
                {RenderPort::Host<RHITexture*>("target"), RenderPort::Host<Color>("tint")},
                {RenderPort::Texture("color")},
                {},
                {},
                [](std::span<const RenderParameter>) { return MakeUnique<ClearTarget>(); }};
    }

    bool Build(zen::rc::RenderBuild& build) override
    {
        using namespace zen;
        using namespace zen::rc;
        RHITexture* const* target = build.Input<RHITexture*>("target");
        const Color*       tint   = build.Input<Color>("tint");
        bool               valid  = target && *target && tint;
        if (valid)
        {
            RDGResourceManager& resources = *build.Graph().GetResourceManager();
            const RDGTexture output = resources.CreateVersion(resources.ImportTexture(*target, RDGImportContents::eUndefined));
            build.Graph().AddTransferPass(build.Instance()).ClearTexture(output, *tint);
            valid = build.Output("color", output);
        }
        return valid;
    }
};
} // namespace example
