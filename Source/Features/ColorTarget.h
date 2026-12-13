#pragma once

#include "ZenRHI/RHIResource.h"

namespace zen::rc::features
{
using Image = RHIResourcePtr<RHITexture>;

inline bool SupportsColorTarget(const RHITextureCreateInfo& info, RHITextureUsageFlagBits usage)
{
    return info.type == RHITextureType::e2D && info.width > 0 && info.height > 0 && info.width <= INT32_MAX
        && info.height <= INT32_MAX && info.depth == 1 && info.arrayLayers == 1 && info.mipmaps == 1
        && info.samples == SampleCount::e1 && GetTextureFormatBlockInfo(info.format).bytes != 0
        && !FormatIsDepthOnly(info.format) && !FormatIsDepthStencil(info.format) && !FormatIsStencilOnly(info.format)
        && info.usageFlags.HasFlag(usage);
}
} // namespace zen::rc::features
