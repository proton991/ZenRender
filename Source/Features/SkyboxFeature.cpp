#include "ZenRender/Features/SkyboxFeature.h"
#include "ZenRender/Features/SceneInputs.h"
#include "ZenRender/Features/SkyboxRenderer.h"
#include "ZenRender/Scene/SceneResources.h"
#include "ZenRender/Scene/SceneData.h"

namespace zen::rc
{
RenderFeatureType SkyboxFeature::Type()
{
    RenderFeatureType type = MakeSceneFeature<SkyboxFeature>(
        "Skybox",
        {RenderPort::Host<SceneSelection>("selection"), RenderPort::Host<SkyboxRenderer*>("skybox"),
         RenderPort::Host<RenderView>("view"), RenderPort::Texture("color")},
        {RenderPort::Texture("color"), RenderPort::Host<bool>("skyVisible")});
    type.defaults = {{"visible", true}};
    type.create   = [](std::span<const RenderParameter> values) -> UniquePtr<RenderFeature> {
        return MakeUnique<SkyboxFeature>(std::get<bool>(values[0].value));
    };
    return type;
}

bool SkyboxFeature::Build(RenderBuild& build)
{
    const SceneSelection*  selection = build.Input<SceneSelection>("selection");
    SkyboxRenderer* const* skybox    = build.Input<SkyboxRenderer*>("skybox");
    const RenderView*      view      = build.Input<RenderView>("view");
    const RDGTexture       color     = build.Texture("color");
    const bool             draw =
        selection && selection->scene && (selection->UsesLighting() || selection->debug.output == DebugOutput::eVoxels);
    const bool valid = selection && color && (!draw || (skybox && *skybox && view && view->depth));
    if (valid && draw)
    {
        (*skybox)->RecordPendingEnvironment(build.Graph(), selection->scene->GetEnvTexture());
    }
    if (valid && draw && !selection->forwardTarget.value_or(false))
    {
        if (!m_visible)
        {
            build.Graph().AddTransferPass("SkyboxClear").ClearTexture(color, Color(0.0f, 0.0f, 0.0f, 1.0f));
        }
        else
        {
            const SceneResources& scene = *selection->scene;
            const EnvTexture&     env   = scene.GetEnvTexture();
            RHIGfxPipelineStates  states{};
            states.primitiveType               = RHIDrawPrimitiveType::eTriangleList;
            states.rasterizationState.cullMode = RHIPolygonCullMode::eDisabled;
            states.depthStencilState =
                RHIGfxPipelineDepthStencilState::Create(true, false, RHIDepthCompareOperator::eLessOrEqual);
            states.colorBlendState.AddAttachment();
            states.dynamicStates.Enable(RHIDynamicState::eScissor, RHIDynamicState::eViewport);

            RDGGraphicsPassDesc pass{};
            pass.SetPassTag("SkyboxDraw");
            pass.SetShaderProgramName("SkyboxRenderSP");
            pass.AddColorOutput(color);
            pass.AddDepthStencilOutput(view->depth, RHIRenderTargetLoadOp::eClear, RHIRenderTargetStoreOp::eStore);
            pass.SetRenderArea(0, 0, view->width, view->height);
            pass.SetPipelineStates(states);
            pass.BindSampledTexture("samplerEnv", env.pPrefilteredSampler, env.pSkybox->GetDefaultView());
            pass.BindValue("uCameraData", scene.GetCameraUniformData(), sizeof(sg::CameraUniformData));
            pass.BindValue("uSceneData", scene.GetSceneUniformData(), sizeof(SceneUniformData));
            build.Graph().AddGraphicsPass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) {
                encoder.Draw(3, 1);
            });
        }
    }
    return valid && build.Output("color", color) && build.Output("skyVisible", m_visible);
}
} // namespace zen::rc
