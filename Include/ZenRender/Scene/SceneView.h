#pragma once

#include "ZenRHI/RHIResource.h"
#include <array>
#include <span>

namespace zen::rc
{
// The host validates the index data when uploading. Indices are local to the specified
// vertex range, with firstVertex applied by the indexed draw.
struct SceneDraw
{
    uint32_t firstIndex{0};
    uint32_t indexCount{0};
    uint32_t firstVertex{0};
    uint32_t vertexCount{0};
};

// One tightly packed vertex stream, one index stream and an ordered list of visible triangles.
// All pointers and the draw span are borrowed through Render. The host keeps the buffers
// alive and their contents unchanged through their final GPU use.
struct SceneView
{
    RHIBuffer*                 vertices{nullptr};
    RHIBuffer*                 indices{nullptr};
    DataFormat                 indexFormat{DataFormat::eR32UInt};
    std::span<const SceneDraw> draws;
    // Column-major float4x4, supplied as a 64-byte vertex shader push constant.
    std::array<float, 16> worldToClip{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};
} // namespace zen::rc
