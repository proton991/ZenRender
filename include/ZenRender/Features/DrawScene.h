#pragma once

#include "ZenRender/Renderer/Renderer.h"
#include "ZenRender/Scene/SceneView.h"

namespace zen::rc::features
{
// DrawScene(view, target) -> color. The registry retains the supplied vertex/fragment shader.
// Its packed vertex input and vertex push constant layout must match the SceneView contract.
bool RegisterDrawScene(RenderFeatureRegistry& registry, RHIShader* shader);
} // namespace zen::rc::features
