#include "Example.h"
#include "TriangleScene.h"
#include <ZenRender/RDG/RDGDebugSnapshot.h>
#include <ZenRender/Features/DeferredLightingRenderer.h>
#include <ZenRender/Renderer/RendererServer.h>
#include <ZenRender/Renderer/ShaderPrograms.h>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{
using namespace zen;
using namespace zen::rc;

constexpr uint32_t kSide   = 128;
constexpr uint32_t kPixels = kSide * kSide;
constexpr uint64_t kView   = 1;

bool CheckPasses(const RDGDebugSnapshot& frame, bool hardware)
{
    struct ExpectedPass
    {
        const char* feature;
        const char* pass;
    };
    const ExpectedPass expected[]{
        {"GBuffer", "OffScreen"},
        {"WorldRadianceCache", "WorldCacheResolve"},
        {"ScreenProbe", hardware ? "ScreenProbeTraceHits" : "ScreenProbeTrace"},
        {"GlossyReflections", "GlossyTemporal"},
        {"ScreenProbeGather", "ScreenProbeGather"},
        {"Lighting", "SceneLighting"},
        {"ToneMapping", "CaptureLinearLuminance"},
    };
    bool valid = frame.accepted;
    for (const ExpectedPass& stage : expected)
    {
        bool found = false;
        for (const RDGDebugPass& pass : frame.passes)
        {
            if (pass.live && pass.view == kView && pass.featureInstance == stage.feature && pass.name == stage.pass)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            std::fprintf(stderr, "Missing live pass %s from %s\n", stage.pass, stage.feature);
            valid = false;
        }
    }
    return valid;
}

bool CheckPixels(RHIBuffer& readback)
{
    // The stock linear capture packs luminance, probe age, then interleaved RGB.
    // The center sees the red triangle with accumulated history, the corner sees only blue sky.
    const uint8_t* bytes = readback.Map();
    bool           valid = bytes != nullptr;
    if (valid)
    {
        constexpr uint32_t center = kSide / 2 * kSide + kSide / 2;
        float              age, triangle[3], sky[3];
        std::memcpy(&age, bytes + (kPixels + center) * sizeof(float), sizeof(age));
        std::memcpy(triangle, bytes + (2 * kPixels + 3 * center) * sizeof(float), sizeof(triangle));
        std::memcpy(sky, bytes + 2 * kPixels * sizeof(float), sizeof(sky));
        readback.Unmap();
        std::printf("Triangle RGB %.3f %.3f %.3f, sky RGB %.3f %.3f %.3f, probe age %.2f\n", triangle[0], triangle[1],
                    triangle[2], sky[0], sky[1], sky[2], age);
        valid = std::isfinite(age) && age > 0 && triangle[0] > triangle[1] && triangle[0] > triangle[2] && sky[2] > sky[1]
             && sky[1] > sky[0];
        for (uint32_t i = 0; i < 3; ++i)
        {
            valid = valid && std::isfinite(triangle[i]) && triangle[i] >= 0 && std::isfinite(sky[i]) && sky[i] >= 0;
        }
    }
    return valid;
}

bool Draw(RenderDevice& device, RendererServer& server, const RenderView& view, RHIBuffer& readback)
{
    DeferredLightingRenderer& lighting = *server.RequestDeferredLightingRenderer();
    RDGDebugSnapshot          frame;
    bool                      valid = server.PrecacheSceneView(view);
    // Compute may submit PBR frames while preparing its distance field.
    // Keep the view stable for four GI frames and capture only the last.
    uint32_t settled = 0;
    for (uint32_t i = 0; valid && settled < 4 && i < 256; ++i)
    {
        const bool capture = settled == 3;
        lighting.SetLuminanceCapture(capture ? &readback : nullptr, true);
        const RenderFrameResult result =
            server.DispatchRenderWorkloads(view, nullptr, true, nullptr, capture ? &frame : nullptr);
        const bool gi = server.GetRenderingStatus().effective == RenderAlgorithm::eVoxelGI;
        valid         = result == RenderFrameResult::eSubmitted && (gi || server.IsPreparingGI());
        settled       = gi && !server.IsRefiningGI() ? settled + 1 : 0;
        device.NextFrame();
    }
    // Offscreen submissions report native acceptance. Wait for GPU completion before mapping.
    device.WaitForPreviousFrames();
    const bool hardware = server.RequestVoxelGI()->UsesRayTracingPipeline();
    valid               = valid && settled == 4 && !device.AreSubmissionsBlocked() && lighting.WasLuminanceRecorded()
                       && CheckPasses(frame, hardware) && CheckPixels(readback);
    if (!valid)
    {
        std::fprintf(stderr, "Scene verification failed after %u settled GI frames. %s %s\n", settled,
                     server.GetRenderingStatus().fallbackReason.c_str(),
                     device.GetCurrentFrameRDG()->GetResult().message.c_str());
    }
    else
    {
        std::printf("Verified screen-probe GI using %s\n", hardware ? "hardware ray tracing" : "compute");
    }
    return valid;
}

bool Run(RenderDevice& device)
{
    TextureFormat format;
    format.width = format.height = kSide;
    format.depth                 = 1;
    format.format                = DataFormat::eR8G8B8A8UNORM;
    const RHIResourcePtr<RHITexture> color =
        RHIResourcePtr<RHITexture>::Adopt(device.CreateTextureColorRT(format, {}, "Color"));
    format.format = DataFormat::eD32SFloat;
    const RHIResourcePtr<RHITexture> depth =
        RHIResourcePtr<RHITexture>::Adopt(device.CreateTextureDepthStencilRT(format, {}, "Depth"));
    const RenderView    view{color.Get(), depth.Get(), kSide, kSide, kView};
    RHIBufferCreateInfo info;
    info.size         = kPixels * 5 * sizeof(float);
    info.allocateType = RHIBufferAllocateType::eCPURead;
    info.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
    const RHIResourcePtr<RHIBuffer> readback = RHIResourcePtr<RHIBuffer>::Adopt(device.CreateBuffer(info));

    // All scene resources and attachments outlive the server that borrows them.
    example::TriangleScene scene(device);
    RendererSettings       settings;
    settings.algorithm = RenderAlgorithm::eVoxelGI;
    ApplyVoxelGIPreset(VoxelGIPreset::Optimal, settings.gi);
    RendererServer server(device, settings);
    bool           valid = color && depth && readback && scene.Init(*server.RequestSkyboxRenderer());
    if (valid)
    {
        server.SetRenderScene(&scene);
        valid = Draw(device, server, view, *readback.Get());
    }
    return valid;
}
} // namespace

int main(int argc, char** argv)
{
    zen::UniquePtr<zen::RHICommandListExecutor> executor = example::CreateExecutor(argc, argv);
    bool                                        success  = false;
    if (executor)
    {
        zen::rc::RenderDevice device(std::move(executor), true, STOCK_SHADER_DIR);
        device.Init();
        if (!device.GetGPUMemoryStats().budgetAvailable)
        {
            std::fprintf(stderr, "Screen-probe GI requires GPU memory budget reporting for the world cache.\n");
        }
        else
        {
            success = zen::rc::BuildShaderPrograms(device) && Run(device);
        }
    }
    return success ? 0 : 1;
}
