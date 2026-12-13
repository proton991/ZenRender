#pragma once
#include "ZenRender/Renderer/Renderer.h"

namespace zen::rc
{
struct SkyboxFeature final : RenderFeature
{
    explicit SkyboxFeature(bool visible = true) : m_visible(visible) {}
    static RenderFeatureType Type();
    bool                     Build(RenderBuild& build) override;

private:
    bool m_visible;
};
} // namespace zen::rc
