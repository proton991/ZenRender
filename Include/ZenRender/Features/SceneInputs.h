#pragma once
#include "ZenRender/Scene/SceneResources.h"
#include "ZenRender/Scene/RenderView.h"
#include "ZenRender/Features/SceneCulling.h"
#include "ZenRender/Features/DebugVisualization.h"
#include "ZenRender/Renderer/Renderer.h"
#include <optional>

namespace zen::rc
{
class HybridGIRenderer;
class SkyboxRenderer;
class DeferredLightingRenderer;
class VoxelizerBase;
class VoxelGIRenderer;
class SceneShadowRenderer;
class RenderOverlay;

template <class Feature>
RenderFeatureType MakeSceneFeature(NameID name, HeapVector<RenderPort> inputs, HeapVector<RenderPort> outputs)
{
    return {
        name, std::move(inputs), std::move(outputs), {}, {}, [](std::span<const RenderParameter>) -> UniquePtr<RenderFeature> {
            return MakeUnique<Feature>();
        }};
}

// Host inputs are borrowed for one build. Rebind the services each frame because
// settings changes can replace GI resources between builds of the same view.
struct SceneSelection
{
    SceneResources*       scene; // Null for a presentation-only frame.
    const DebugSelection& debug;
    // Only the complete scene pipeline guarantees a full-view tone map after forward lighting.
    // Standalone features leave the target undecided and keep the workspace background.
    std::optional<bool> forwardTarget{};

    bool UsesLighting() const
    {
        const bool hybridDebug = debug.output >= DebugOutput::eGIRawSky && debug.output <= DebugOutput::eGICache;
        return scene && (debug.output == DebugOutput::eFinal || debug.output == DebugOutput::eDepth || hybridDebug);
    }

    bool UsesGBufferDebug() const
    {
        return scene && (debug.output == DebugOutput::eAlbedo || debug.output == DebugOutput::eNormal);
    }
};

struct LightingResources
{
    DeferredLightingRenderer& renderer;
    SceneCullingResult&       gpuCulling;
    bool&                     recorded;
};

// Preparation can stage a history update even if lighting falls back to PBR.
// The host resolves attempted work after success, rejection or precache.
struct ShadowResources
{
    SceneShadowRenderer& renderer;
    bool&                recorded;
};

struct GIResources
{
    VoxelGIRenderer& renderer;
    RenderOption&    option;
    std::string&     fallbackReason;
    bool&            visibilityRecorded;
    bool&            giRecorded;
};

struct ScenePresentation
{
    RHIViewport*   viewport;
    RenderOverlay* overlay;
};

// Each producing feature owns its intermediate for the duration of the build.
struct SceneVisibility
{
    VoxelGIRenderer* gi{nullptr};
    bool             shadowMaps{false};
};

struct GBufferTextures;
class WorldRadianceCache;

// A gather publishes these bindings only after recording the complete signal.
// Handles belong to this view's open RDG. The sampler and optional auxiliary
// services are borrowed through the build. An absent sampler selects PBR.
struct LightingSources
{
    void BindLightingInputs(RDGPassDescBase& pass, const GBufferTextures& surfaces) const;
    void BindForwardLightingInputs(RDGPassDescBase& pass, const GBufferTextures& surfaces) const;

    RHISampler*               sampler{nullptr};
    RDGTexture                sky;
    RDGTexture                specular;
    RDGTexture                bounce;
    RDGTexture                probeAge;
    glm::uvec4                reflection{};
    bool                      shadowReuse{false};
    bool                      sampleLocalLights{false};
    const WorldRadianceCache* cache{nullptr};
    VoxelGIRenderer*          gi{nullptr};
    SceneShadowRenderer*      shadows{nullptr};
    const HybridGIRenderer*   debug{nullptr};
};
} // namespace zen::rc
