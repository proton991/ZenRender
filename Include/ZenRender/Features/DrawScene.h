#pragma once

#include "ZenRender/Renderer/Renderer.h"
#include "ZenRender/Scene/SceneView.h"

namespace zen::rc::features
{
// DrawScene(view, target) -> color. The registry retains the supplied vertex/fragment shader.
// Its packed vertex input and vertex push constant layout must match the SceneView contract.
bool RegisterDrawScene(RenderFeatureRegistry& registry, RHIShader* shader);

// TexturedScene(view, target, albedo) -> color. The sampler2D binding is named albedoTexture.
bool RegisterTexturedScene(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler);
// SceneGBuffer(view, target, albedo) -> baseColor, normal. Uses target for the render extent.
// Outputs are linear RGBA8 and signed world-space RGBA16F (w = coverage) respectively.
bool RegisterSceneGBuffer(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler);
// SceneLighting(target, baseColor, normal) -> color. A full-screen triangle samples
// baseColorBuffer and normalBuffer from this build at the exact target extent.
bool RegisterSceneLighting(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler);
} // namespace zen::rc::features
