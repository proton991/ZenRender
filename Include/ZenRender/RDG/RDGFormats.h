#pragma once
#include "ZenRHI/RHICommon.h"

namespace zen::rc
{
enum class TextureDimension : uint32_t
{
    e1D   = 0,
    e2D   = 1,
    e3D   = 2,
    eCube = 3,
    eMax  = 4
};

struct TextureFormat
{
    DataFormat       format{DataFormat::eUndefined};
    TextureDimension dimension{TextureDimension::e2D};
    SampleCount      sampleCount{SampleCount::e1};
    uint32_t         width{0};
    uint32_t         height{0};
    uint32_t         depth{0};
    uint32_t         arrayLayers{1};
    uint32_t         mipmaps{1};
    bool             mutableFormat{false};
};

struct TextureUsageHint
{
    bool copyUsage : 1;
};

struct TextureViewFormat
{
    DataFormat       format{DataFormat::eUndefined};
    TextureDimension dimension{TextureDimension::e1D};
    uint32_t         arrayLayers{1};
    uint32_t         mipmaps{1};
    uint32_t         baseMipLevel{0};
    uint32_t         baseArrayLayer{0};
    bool             arrayView{false};
    RHIComponentMapping components{};
};
} // namespace zen::rc
