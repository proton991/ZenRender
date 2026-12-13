#include "ZenRender/Features/DrawScene.h"
#include "ColorTarget.h"

namespace zen::rc::features
{
namespace
{
constexpr DataFormat kBaseColor = DataFormat::eR8G8B8A8UNORM;
constexpr DataFormat kNormal    = DataFormat::eR16G16B16A16SFloat;

bool Samples(const RHIShaderGroupInfo& layout, std::span<const NameID> expected)
{
    size_t count = 0;
    bool   valid = true;
    for (const RHIShaderResourceDescriptorTable::value_type& set : layout.SRDTable)
    {
        for (const RHIShaderResourceDescriptor& descriptor : set)
        {
            valid = valid && descriptor.type == RHIShaderResourceType::eSamplerWithTexture && descriptor.arraySize == 1
                 && !descriptor.bindless && count < expected.size() && descriptor.name == expected[count];
            ++count;
        }
    }
    return valid && count == expected.size();
}

uint32_t VertexStride(const RHIShaderCreateInfo& info, bool textured)
{
    uint32_t                               stride   = 0;
    const RHIFlags<RHIShaderStageFlagBits> expected = RHIShaderStageFlagBits::eVertex | RHIShaderStageFlagBits::eFragment;
    if (info.reflection && info.stageFlags == expected)
    {
        const RHIShaderGroupInfo& layout  = *info.reflection;
        const NameID              texture = "albedoTexture";
        if (Samples(layout, {&texture, textured ? 1u : 0u}) && layout.pushConstants.size == sizeof(SceneView::worldToClip)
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

RDGGraphicsPassDesc ScenePass(NameID name, RHIShader* shader, const RHITexture& target, RDGTexture color)
{
    RDGGraphicsPassDesc pass;
    pass.SetPassTag(name);
    pass.SetShader(shader);
    pass.allowCulling                               = true;
    pass.pipelineStates.rasterizationState.cullMode = RHIPolygonCullMode::eDisabled;
    pass.pipelineStates.depthStencilState =
        RHIGfxPipelineDepthStencilState::Create(false, false, RHIDepthCompareOperator::eAlways);
    pass.pipelineStates.colorBlendState.AddAttachment();
    pass.pipelineStates.dynamicStates.Enable(RHIDynamicState::eScissor, RHIDynamicState::eViewport);
    pass.SetRenderArea(0, 0, static_cast<int32_t>(target.GetWidth()), static_cast<int32_t>(target.GetHeight()));
    pass.AddColorOutput(color, RHIRenderTargetLoadOp::eClear);
    return pass;
}

RHITexture* ColorTarget(RenderBuild& build)
{
    const Image* target = build.Input<Image>("target");
    const bool   valid  = target && *target
                       && SupportsColorTarget((*target)->GetBaseInfo(), RHITextureUsageFlagBits::eColorAttachment)
                       && GetTextureFormatPixelSize((*target)->GetFormat()) != 0;
    return valid ? target->Get() : nullptr;
}

RDGTexture ImportColor(RDGResourceManager& resources, RHITexture* target)
{
    const RDGTexture imported = resources.ImportTexture(target, RDGImportContents::eUndefined);
    return imported ? resources.CreateVersion(imported) : RDGTexture{};
}

RDGTexture Attachment(RDGResourceManager& resources, const RHITexture& target, NameID name, DataFormat format)
{
    RDGTextureDesc desc;
    desc.name             = name;
    desc.texFormat.width  = target.GetWidth();
    desc.texFormat.height = target.GetHeight();
    desc.texFormat.depth  = 1;
    desc.texFormat.format = format;
    desc.usageFlags.SetFlags(RHITextureUsageFlagBits::eColorAttachment, RHITextureUsageFlagBits::eSampled);
    return resources.CreateVersion(resources.CreateTexture(desc));
}

class DrawScene final : public RenderFeature
{
public:
    DrawScene(const RHIResourcePtr<RHIShader>&  shader,
              const RHIResourcePtr<RHISampler>& sampler,
              uint32_t                          stride,
              bool                              deferred) :
        m_shader(shader), m_sampler(sampler), m_stride(stride), m_deferred(deferred)
    {}

    bool Build(RenderBuild& build) override
    {
        const SceneView* view   = build.Input<SceneView>("view");
        RHITexture*      target = ColorTarget(build);
        bool             valid  = view && target && ValidateDraws(*view, m_stride);
        if (valid)
        {
            RDGResourceManager& resources = *build.Graph().GetResourceManager();
            const RDGTexture    color =
                m_deferred ? Attachment(resources, *target, "BaseColor", kBaseColor) : ImportColor(resources, target);
            RDGGraphicsPassDesc pass = ScenePass(m_deferred ? "SceneGBuffer" : "DrawScene", m_shader.Get(), *target, color);
            RDGTexture          normal;
            if (m_deferred)
            {
                normal = Attachment(resources, *target, "Normal", kNormal);
                pass.pipelineStates.colorBlendState.AddAttachment();
                pass.AddColorOutput(normal);
            }
            if (m_sampler)
            {
                pass.BindSampledTexture("albedoTexture", m_sampler.Get(), build.Texture("albedo"));
            }
            if (!view->draws.empty())
            {
                pass.BindVertexBuffer(resources.ImportBuffer(view->vertices));
                pass.BindIndexBuffer(resources.ImportBuffer(view->indices), view->indexFormat);
            }
            build.Graph().AddGraphicsPass(std::move(pass)).RecordPassCommands(std::bind_front(RecordDraws, view));
            valid = build.Graph().GetResult() && build.Output(m_deferred ? "baseColor" : "color", color)
                 && (!m_deferred || build.Output("normal", normal));
        }
        return valid;
    }

private:
    RHIResourcePtr<RHIShader>  m_shader;
    RHIResourcePtr<RHISampler> m_sampler;
    uint32_t                   m_stride;
    bool                       m_deferred;
};

class SceneLighting final : public RenderFeature
{
public:
    SceneLighting(const RHIResourcePtr<RHIShader>& shader, const RHIResourcePtr<RHISampler>& sampler) :
        m_shader(shader), m_sampler(sampler)
    {}

    bool Build(RenderBuild& build) override
    {
        RHITexture*         target    = ColorTarget(build);
        const RDGTexture    baseColor = build.Texture("baseColor");
        const RDGTexture    normal    = build.Texture("normal");
        RDGResourceManager& resources = *build.Graph().GetResourceManager();
        RDGTextureDesc      desc;
        bool                valid = target != nullptr;
        for (RDGTexture attachment : {baseColor, normal})
        {
            valid = valid && resources.GetTextureDesc(attachment, desc) && desc.texFormat.width == target->GetWidth()
                 && desc.texFormat.height == target->GetHeight();
        }
        if (valid)
        {
            const RDGTexture    color = ImportColor(resources, target);
            RDGGraphicsPassDesc pass  = ScenePass("SceneLighting", m_shader.Get(), *target, color);
            pass.BindSampledTexture("baseColorBuffer", m_sampler.Get(), baseColor);
            pass.BindSampledTexture("normalBuffer", m_sampler.Get(), normal);
            build.Graph().AddGraphicsPass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) {
                encoder.Draw(3, 1, 0, 0);
            });
            valid = build.Graph().GetResult() && build.Output("color", color);
        }
        return valid;
    }

private:
    RHIResourcePtr<RHIShader>  m_shader;
    RHIResourcePtr<RHISampler> m_sampler;
};

bool RegisterGeometry(RenderFeatureRegistry& registry, NameID name, RHIShader* shader, RHISampler* sampler, bool deferred)
{
    const uint32_t    stride = shader ? VertexStride(shader->GetCreateInfo(), sampler != nullptr) : 0;
    RenderFeatureType type;
    type.name   = name;
    type.inputs = {RenderPort::Host<SceneView>("view"), RenderPort::Host<Image>("target")};
    if (sampler)
    {
        type.inputs.push_back(RenderPort::Texture("albedo"));
    }
    if (deferred)
    {
        type.outputs      = {RenderPort::Texture("baseColor", kBaseColor), RenderPort::Texture("normal", kNormal)};
        type.allowCulling = true;
    }
    else
    {
        type.outputs = {RenderPort::Texture("color")};
    }
    type.create = [owner = RHIResourcePtr<RHIShader>(shader), texture = RHIResourcePtr<RHISampler>(sampler), stride,
                   deferred](std::span<const RenderParameter>) {
        return MakeUnique<DrawScene>(owner, texture, stride, deferred);
    };
    return stride && registry.Register(std::move(type));
}
} // namespace

bool RegisterDrawScene(RenderFeatureRegistry& registry, RHIShader* shader)
{
    return RegisterGeometry(registry, "DrawScene", shader, nullptr, false);
}

bool RegisterTexturedScene(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler)
{
    return sampler && RegisterGeometry(registry, "TexturedScene", shader, sampler, false);
}

bool RegisterSceneGBuffer(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler)
{
    return sampler && RegisterGeometry(registry, "SceneGBuffer", shader, sampler, true);
}

bool RegisterSceneLighting(RenderFeatureRegistry& registry, RHIShader* shader, RHISampler* sampler)
{
    const RHIShaderCreateInfo info = shader ? shader->GetCreateInfo() : RHIShaderCreateInfo{};
    const NameID              names[]{"baseColorBuffer", "normalBuffer"};
    return sampler && info.reflection
        && info.stageFlags == (RHIShaderStageFlagBits::eVertex | RHIShaderStageFlagBits::eFragment)
        && info.reflection->pushConstants.size == 0 && info.reflection->vertexInputAttributes.empty()
        && Samples(*info.reflection, names)
        && registry.Register({"SceneLighting",
                              {RenderPort::Host<Image>("target"), RenderPort::Texture("baseColor", kBaseColor),
                               RenderPort::Texture("normal", kNormal)},
                              {RenderPort::Texture("color")},
                              {},
                              {},
                              [owner = RHIResourcePtr<RHIShader>(shader), texture = RHIResourcePtr<RHISampler>(sampler)](
                                  std::span<const RenderParameter>) { return MakeUnique<SceneLighting>(owner, texture); }});
}
} // namespace zen::rc::features
