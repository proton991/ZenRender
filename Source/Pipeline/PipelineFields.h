#pragma once

#include "ZenRHI/RHIResource.h"

namespace zen::rc::pipeline
{
// One field order for live cache keys and warmup decoding. Never serialize C++
// object representations, including bitset padding or texture/view addresses.
template <class Archive, class... Values> void Fields(Archive& archive, Values&... values)
{
    (archive.Field(values), ...);
}

template <class Archive, class Stencil> void StencilFields(Archive& archive, Stencil& op)
{
    Fields(archive, op.fail, op.pass, op.depthFail, op.compare, op.compareMask, op.writeMask, op.reference);
}

template <class Archive, class Attachment> void BlendFields(Archive& archive, Attachment& attachment)
{
    Fields(archive, attachment.enableBlend, attachment.srcColorBlendFactor, attachment.dstColorBlendFactor,
           attachment.colorBlendOp, attachment.srcAlphaBlendFactor, attachment.dstAlphaBlendFactor, attachment.alphaBlendOp,
           attachment.colorWriteMask);
}

template <class Archive, class Raster, class Samples, class Depth, class Blend>
void FixedFields(Archive& archive, Raster& raster, Samples& samples, Depth& depth, Blend& blend)
{
    Fields(archive, raster.enableDepthClamp, raster.discardPrimitives, raster.wireframe, raster.cullMode, raster.frontFace,
           raster.enableDepthBias, raster.depthBiasConstantFactor, raster.depthBiasClamp, raster.depthBiasSlopeFactor,
           raster.lineWidth);

    Fields(archive, samples.sampleCount, samples.enableSampleShading, samples.minSampleShading, samples.enableAlphaToCoverage,
           samples.enableAlphaToOne, samples.sampleMasks);

    Fields(archive, depth.enableDepthTest, depth.enableDepthWrite, depth.depthCompareOp, depth.enableDepthBoundsTest,
           depth.enableStencilTest, depth.minDepthBounds, depth.maxDepthBounds);
    StencilFields(archive, depth.frontOp);
    StencilFields(archive, depth.backOp);

    Fields(archive, blend.enableLogicOp, blend.logicOp, blend.attachmentIdx, blend.attachmentsMask);
    for (uint32_t i = 0; i < MAX_NUM_COLOR_ATTACHMENTS; ++i)
    {
        if (blend.attachmentsMask.test(i))
        {
            BlendFields(archive, blend.attachments[i]);
        }
    }
    Fields(archive, blend.blendConstants.r, blend.blendConstants.g, blend.blendConstants.b, blend.blendConstants.a);
}

// Native creation evaluates Rect2<int>::Width/Height even for dynamic state.
// Check the difference before narrowing. Only a baked rectangle needs a positive extent.
inline bool RenderAreaFits(const Rect2<int>& area, int minimumExtent)
{
    const int64_t width  = int64_t(area.maxX) - area.minX;
    const int64_t height = int64_t(area.maxY) - area.minY;
    return width >= minimumExtent && width <= INT32_MAX && height >= minimumExtent && height <= INT32_MAX;
}

template <class Archive, class State, class Layout> bool GraphicsFields(Archive& archive, State& state, Layout& layout)
{
    archive.Field(state.primitiveType);
    FixedFields(archive, state.rasterizationState, state.multiSampleState, state.depthStencilState, state.colorBlendState);
    Fields(archive, state.dynamicStates.enabledStates, layout.numColorRenderTargets, layout.hasDepthStencilRT);

    bool valid = layout.numColorRenderTargets <= MAX_NUM_COLOR_ATTACHMENTS
              && state.colorBlendState.attachmentIdx <= MAX_NUM_COLOR_ATTACHMENTS;
    if (valid)
    {
        // A single static viewport or scissor bakes the layout rectangle into the PSO.
        const bool dynamicViewport = state.dynamicStates.enabledStates.test(ToUnderlying(RHIDynamicState::eViewport));
        const bool dynamicScissor  = state.dynamicStates.enabledStates.test(ToUnderlying(RHIDynamicState::eScissor));
        if (!dynamicViewport || !dynamicScissor)
        {
            Fields(archive, layout.renderArea.minX, layout.renderArea.minY, layout.renderArea.maxX, layout.renderArea.maxY);
            valid = RenderAreaFits(layout.renderArea, 1)
                 && (dynamicScissor || (layout.renderArea.minX >= 0 && layout.renderArea.minY >= 0));
        }
        for (uint32_t i = 0; i < layout.numColorRenderTargets; ++i)
        {
            archive.Field(layout.colorRenderTargets[i]);
        }
        if (layout.hasDepthStencilRT)
        {
            archive.Field(layout.depthStencilRenderTarget);
        }
    }
    return valid;
}

template <class Archive, class Group> void RayGroupFields(Archive& archive, Group& group)
{
    Fields(archive, group.type, group.generalShader, group.closestHitShader, group.anyHitShader);
}

template <class Archive, class Constant> void SpecializationFields(Archive& archive, Constant& constant)
{
    Fields(archive, constant.first, constant.second.bits, constant.second.type);
}
} // namespace zen::rc::pipeline
