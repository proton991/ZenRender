#pragma once
#include "ZenRender/Scene/SceneDefs.h"
#include "ZenRender/Features/GI/VoxelGISettings.h"
#include <string>

namespace zen::rc
{
enum class RenderAlgorithm : uint32_t
{
    ePBR,
    eVoxelGI
};

// Values consumed by the stock scene renderer. The host owns scene data and
// resolves any authored light identifier in debug to a live scene light.
struct RendererSettings
{
    RenderAlgorithm        algorithm{RenderAlgorithm::ePBR};
    VoxelGIRuntimeSettings gi;
    DebugSelection         debug;
    bool                   lightMarkers{false};
    float                  lightMarkerSize{0.02f};
};

bool ValidateRendererSettings(const RendererSettings& settings, std::string& error);
} // namespace zen::rc
