#include "ZenRender/Renderer/ScenePipeline.h"
#include "ZenRender/Features/SceneInputs.h"
#include "ZenRender/Features/WorkspaceFeature.h"
#include "ZenRender/Features/SkyboxFeature.h"
#include "ZenRender/Features/SceneCullingFeature.h"
#include "ZenRender/Features/GBufferFeature.h"
#include "ZenRender/Features/ShadowFeature.h"
#include "ZenRender/Features/GI/GIFeatures.h"
#include "ZenRender/Features/LightingFeature.h"
#include "ZenRender/Features/ForwardFeature.h"
#include "ZenRender/Features/ToneMappingFeature.h"
#include "ZenRender/Features/DebugFeature.h"
#include "ZenRender/Features/PresentationFeature.h"

namespace zen::rc
{
namespace
{
// Scene connections use the same port name at both ends. An empty producer
// names a host input, as in RenderSource.
RenderConnection Connect(NameID port, NameID producer = {})
{
    return {port, {producer, port}};
}
} // namespace

bool CreateScenePipeline(RenderPipeline& output)
{
    RenderPipeline pipeline;
    // Persist stable names for the host boundary and for grouping any of the
    // intermediate signals into a subgraph. No scene pointers enter the asset.
    RenderFeatureRegistry& types           = pipeline.registry;
    bool valid                             = types.RegisterHost<DebugOutputDescription*>("DebugOutputDescription")
                                          && types.RegisterHost<ForwardColor>("ForwardColor") && types.RegisterHost<GBufferDraws>("GBufferDraws")
                                          && types.RegisterHost<GBufferTextures>("GBufferTextures") && types.RegisterHost<GIGather>("GIGather")
                                          && types.RegisterHost<GIResources>("GIResources") && types.RegisterHost<GlossyLighting>("GlossyLighting")
                                          && types.RegisterHost<LightingPath>("LightingPath") && types.RegisterHost<LightingResources>("LightingResources")
                                          && types.RegisterHost<LightingSources>("LightingSources")
                                          && types.RegisterHost<std::optional<LightingSources>>("ProbeSources")
                                          && types.RegisterHost<RenderView>("RenderView") && types.RegisterHost<ScenePresentation>("ScenePresentation")
                                          && types.RegisterHost<SceneSelection>("SceneSelection")
                                          && types.RegisterHost<SceneShadowRenderer*>("SceneShadowRenderer")
                                          && types.RegisterHost<SceneVisibility>("SceneVisibility")
                                          && types.RegisterHost<ScreenProbeLighting>("ScreenProbeLighting")
                                          && types.RegisterHost<ShadowResources>("ShadowResources") && types.RegisterHost<SkyboxRenderer*>("SkyboxRenderer")
                                          && types.RegisterHost<VoxelGIRenderer*>("VoxelGIRenderer") && types.RegisterHost<VoxelRadiance>("VoxelRadiance")
                                          && types.RegisterHost<VoxelizerBase*>("VoxelizerBase");

    pipeline.inputs                        = {RenderPort::Host<SceneSelection>("selection"),
                                              RenderPort::Host<RenderView>("view"),
                                              RenderPort::Host<ScenePresentation>("presentation"),
                                              RenderPort::Host<SkyboxRenderer*>("skybox"),
                                              RenderPort::Host<LightingResources>("lighting"),
                                              RenderPort::Host<ShadowResources>("shadowResources"),
                                              RenderPort::Host<GIResources>("gi"),
                                              RenderPort::Host<VoxelizerBase*>("voxelizer"),
                                              RenderPort::Host<DebugOutputDescription*>("description"),
                                              RenderPort::Host<bool>("drawSkybox")};

    const RenderConnection selection       = Connect("selection");
    const RenderConnection view            = Connect("view");
    const RenderConnection presentation    = Connect("presentation");
    const RenderConnection lighting        = Connect("lighting");
    const RenderConnection shadowResources = Connect("shadowResources");
    const RenderConnection workspace       = Connect("color", "Workspace");
    const RenderConnection visibility      = Connect("visibility", "Visibility");
    const RenderConnection surfaces        = Connect("surfaces", "GBuffer");
    const RenderConnection voxelGI         = Connect("voxelGI", "Voxelization");
    const RenderConnection shadows         = Connect("shadows", "Shadows");
    const RenderConnection gather          = Connect("gather", "WorldRadianceCache");
    const RenderConnection probes          = Connect("probes", "ScreenProbe");
    const RenderConnection sources         = Connect("sources", "PixelGather");

    valid = valid && pipeline.AddFeature<WorkspaceFeature>("Workspace", {selection, view, presentation})
         && pipeline.AddFeature<VisibilityFeature>("Visibility", {selection, Connect("gi"), shadowResources})
         && pipeline.AddFeature<SkyboxFeature>("Skybox", {selection, Connect("skybox"), view, workspace}, {}, "drawSkybox",
                                               {workspace, {"skyVisible", {{}, "drawSkybox"}}})
         && pipeline.AddFeature<SceneCullingFeature>("SceneCulling", {selection, lighting, view, visibility})
         && pipeline.AddFeature<GBufferFeature>("GBuffer", {selection, lighting, view, Connect("draws", "SceneCulling")})
         && pipeline.AddFeature<VoxelizationFeature>("Voxelization", {Connect("voxelizer"), visibility, surfaces})
         && pipeline.AddFeature<ShadowFeature>("Shadows", {selection, shadowResources, visibility, voxelGI})
         && pipeline.AddFeature<VoxelRadianceFeature>("VoxelRadiance", {voxelGI, shadows})
         && pipeline.AddFeature<WorldRadianceCacheFeature>(
             "WorldRadianceCache", {Connect("gi"), lighting, view, surfaces, Connect("radiance", "VoxelRadiance")})
         && pipeline.AddFeature<ScreenProbeFeature>("ScreenProbe", {gather})
         && pipeline.AddFeature<GlossyReflectionsFeature>("GlossyReflections", {gather, probes})
         && pipeline.AddFeature<ScreenProbeGatherFeature>("ScreenProbeGather",
                                                          {gather, probes, Connect("glossy", "GlossyReflections")})
         && pipeline.AddFeature<PixelGatherFeature>("PixelGather", {gather, Connect("probeSources", "ScreenProbeGather")})
         && pipeline.AddFeature<LightingFeature>("Lighting", {selection, lighting, view, surfaces, sources,
                                                              Connect("color", "Skybox"), Connect("skyVisible", "Skybox")})
         && pipeline.AddFeature<ForwardFeature>("Forward", {selection, lighting, view, surfaces, Connect("path", "Lighting")})
         && pipeline.AddFeature<ToneMappingFeature>(
             "ToneMapping",
             {selection, lighting, view, sources, Connect("forwardColor", "Forward"), Connect("color", "Lighting")})
         && pipeline.AddFeature<DebugFeature>("Debug", {selection, view, lighting, surfaces, sources, Connect("voxelizer"),
                                                        shadows, Connect("description"), Connect("color", "ToneMapping")})
         && pipeline.AddFeature<PresentationFeature>("Presentation", {presentation, Connect("color", "Debug")});
    pipeline.results = {{"Presentation", "color"}};
    if (valid)
    {
        output = std::move(pipeline);
    }
    return valid;
}
} // namespace zen::rc
