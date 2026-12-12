#include "ZenRender/Features/DrawScene.h"
#include "ColorTarget.h"

namespace zen::rc::features
{
namespace
{
uint32_t VertexStride(const RHIShaderCreateInfo& info)
{
    uint32_t                               stride   = 0;
    const RHIFlags<RHIShaderStageFlagBits> expected = RHIShaderStageFlagBits::eVertex | RHIShaderStageFlagBits::eFragment;
    if (info.reflection && info.stageFlags == expected)
    {
        const RHIShaderGroupInfo& layout = *info.reflection;
        const bool unbound = std::all_of(layout.SRDTable.begin(), layout.SRDTable.end(),
                                         [](const RHIShaderResourceDescriptorTable::value_type& set) { return set.empty(); });
        if (unbound && layout.pushConstants.size == sizeof(SceneView::worldToClip)
            && layout.pushConstants.stageFlags == int64_t(RHIShaderStageFlagBits::eVertex)
            && !layout.vertexInputAttributes.empty())
        {
            stride = layout.vertexBindingStride;
            for (const RHIShaderGroupInfo::VertexInputAttribute& input : layout.vertexInputAttributes)
            {
                const uint32_t bytes = GetTextureFormatPixelSize(input.format);
                if (input.binding != 0 || bytes == 0 || input.offset >= stride || bytes > stride - input.offset)
                {
                    stride = 0;
                    break;
                }
            }
        }
    }
    return stride;
}

bool ValidateDraws(const SceneView& view, uint32_t stride)
{
    bool valid = view.draws.empty();
    if (!valid && stride && view.vertices && view.indices
        && view.vertices->GetUsageFlags().HasFlag(RHIBufferUsageFlagBits::eVertexBuffer)
        && view.indices->GetUsageFlags().HasFlag(RHIBufferUsageFlagBits::eIndexBuffer)
        && (view.indexFormat == DataFormat::eR16UInt || view.indexFormat == DataFormat::eR32UInt))
    {
        constexpr uint64_t addressable = uint64_t(UINT32_MAX) + 1;
        const uint64_t     vertices    = std::min(addressable, view.vertices->GetRequiredSize() / stride);
        const uint64_t     indices =
            std::min(addressable, view.indices->GetRequiredSize() / GetTextureFormatPixelSize(view.indexFormat));
        valid = true;
        for (const SceneDraw& draw : view.draws)
        {
            if (draw.indexCount == 0 || draw.indexCount % 3 != 0 || draw.vertexCount == 0 || draw.firstVertex > INT32_MAX
                || uint64_t(draw.firstVertex) + draw.vertexCount > vertices
                || uint64_t(draw.firstIndex) + draw.indexCount > indices)
            {
                valid = false;
                break;
            }
        }
    }
    return valid;
}

void RecordDraws(const SceneView* view, RDGPassCmdEncoder& encoder)
{
    if (!view->draws.empty())
    {
        encoder.SetPushConstants(view->worldToClip);
        for (const SceneDraw& draw : view->draws)
        {
            encoder.DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.firstVertex, 0);
        }
    }
}

class DrawScene final : public RenderFeature
{
public:
    DrawScene(const RHIResourcePtr<RHIShader>& shader, uint32_t stride) : m_shader(shader), m_stride(stride) {}

    bool Build(RenderBuild& build) override
    {
        const SceneView* view   = build.Input<SceneView>("view");
        const Image*     target = build.Input<Image>("target");
        bool             valid  = view && target && *target
                               && SupportsColorTarget((*target)->GetBaseInfo(), RHITextureUsageFlagBits::eColorAttachment)
                               && GetTextureFormatPixelSize((*target)->GetFormat()) != 0 && ValidateDraws(*view, m_stride);
        if (valid)
        {
            RDGResourceManager& resources = *build.Graph().GetResourceManager();
            const RDGTexture    imported  = resources.ImportTexture(target->Get(), RDGImportContents::eUndefined);
            const RDGTexture    color     = imported ? resources.CreateVersion(imported) : RDGTexture{};
            RDGGraphicsPassDesc pass;
            pass.SetPassTag("DrawScene");
            pass.instanceLabel = build.Instance();
            pass.SetShader(m_shader.Get());
            pass.allowCulling                               = true;
            pass.pipelineStates.rasterizationState.cullMode = RHIPolygonCullMode::eDisabled;
            pass.pipelineStates.depthStencilState =
                RHIGfxPipelineDepthStencilState::Create(false, false, RHIDepthCompareOperator::eAlways);
            pass.pipelineStates.colorBlendState.AddAttachment();
            pass.pipelineStates.dynamicStates.Enable(RHIDynamicState::eScissor, RHIDynamicState::eViewport);
            pass.SetRenderArea(0, 0, static_cast<int32_t>((*target)->GetWidth()), static_cast<int32_t>((*target)->GetHeight()));
            pass.AddColorOutput(color, RHIRenderTargetLoadOp::eClear);
            if (!view->draws.empty())
            {
                pass.BindVertexBuffer(resources.ImportBuffer(view->vertices));
                pass.BindIndexBuffer(resources.ImportBuffer(view->indices), view->indexFormat);
            }
            build.Graph().AddGraphicsPass(std::move(pass)).RecordPassCommands(std::bind_front(RecordDraws, view));
            valid = build.Graph().GetResult() && build.Output("color", color);
        }
        return valid;
    }

private:
    RHIResourcePtr<RHIShader> m_shader;
    uint32_t                  m_stride;
};
} // namespace

bool RegisterDrawScene(RenderFeatureRegistry& registry, RHIShader* shader)
{
    const uint32_t stride = shader ? VertexStride(shader->GetCreateInfo()) : 0;
    return stride != 0
        && registry.Register({"DrawScene",
                              {RenderPort::Host<SceneView>("view"), RenderPort::Host<Image>("target")},
                              {RenderPort::Texture("color")},
                              {},
                              {},
                              [owner = RHIResourcePtr<RHIShader>(shader), stride](std::span<const RenderParameter>) {
                                  return MakeUnique<DrawScene>(owner, stride);
                              }});
}
} // namespace zen::rc::features
