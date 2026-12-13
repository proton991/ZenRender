#include "Example.h"
#include "ClearTarget.h"
#include <ZenRender/Runtime/RenderDevice.h>
#if defined(EXAMPLE_PRESENTATION)
#    include "ExampleWindow.h"
#endif
#include <cstdio>
#include <string_view>

namespace
{
using namespace zen;
using namespace zen::rc;

// One definition runs against an application target or the current viewport attachments.
bool RunFrames(RenderDevice& device, RHIViewport* viewport)
{
    device.Init(viewport);
    Renderer           renderer(device.GetRDGContext());
    RenderPipeline     pipeline;
    const RenderSource target = pipeline.AddInput<RHITexture*>("image");
    const RenderSource tint   = pipeline.AddInput<Color>("tint");
    pipeline.results          = {{"Background", "color"}};
    bool valid                = pipeline.AddFeature<example::ClearTarget>("Background", {{"target", target}, {"tint", tint}})
                             && renderer.Configure(pipeline);

    RHITexture* offscreen     = nullptr;
    if (!viewport && valid)
    {
        TextureFormat format;
        format.format = DataFormat::eR8G8B8A8UNORM;
        format.width  = 320;
        format.height = 240;
        offscreen     = device.CreateTextureColorRT(format, {true}, "Offscreen");
        valid         = offscreen != nullptr;
    }
    // Exercise slot reuse and a resize without rebuilding the renderer.
    for (uint32_t frame = 0; valid && frame < 6; ++frame)
    {
        if (viewport && frame == 3)
        {
            device.ResizeViewport(viewport, 512, 384);
        }
        device.PrepareFrame(viewport);
        RHITexture*             image     = viewport ? viewport->GetColorBackBuffer() : offscreen;
        const Color             tintValue = frame % 2 ? Color(0.04f, 0.35f, 0.4f, 1.0f) : Color(0.1f, 0.15f, 0.5f, 1.0f);
        const RenderInput       inputs[]{RenderInput::Bind("image", image), RenderInput::Bind("tint", tintValue)};
        const RenderFrameResult result = device.DispatchFrame({&renderer, 1, inputs, viewport});
        valid                          = result == RenderFrameResult::eSubmitted;
        device.NextFrame();
    }
    device.WaitForPreviousFrames();
    device.DestroyTexture(offscreen);
    if (!valid)
    {
        std::fprintf(stderr, "%s %s\n", renderer.GetError().c_str(), device.GetCurrentFrameRDG()->GetResult().message.c_str());
    }
    return valid && !device.AreSubmissionsBlocked();
}

#if defined(EXAMPLE_PRESENTATION)
bool Present(int argc, char** argv)
{
    SDL_Window* window = SDL_Init(SDL_INIT_VIDEO) ? SDL_CreateWindow("Frame loop", 640, 480, SDL_WINDOW_VULKAN) : nullptr;
    bool        valid  = false;
    if (window)
    {
        RHIDeviceDesc desc;
        desc.surfaceExtensions                     = example::WindowExtensions;
        UniquePtr<RHICommandListExecutor> executor = example::CreateExecutor(argc, argv, desc);
        if (executor)
        {
            const VulkanSurfaceProvider provider{example::MakeSurface, nullptr};
            RenderDevice                device(std::move(executor));
            RHIViewport*                viewport = device.CreateViewport({window, &provider}, 640, 480);
            valid                                = viewport && RunFrames(device, viewport);
        }
        SDL_DestroyWindow(window);
    }
    SDL_Quit();
    return valid;
}
#endif
} // namespace

int main(int argc, char** argv)
{
    bool valid = false;
#if defined(EXAMPLE_PRESENTATION)
    if (argc == 3 && std::string_view(argv[2]) == "--present")
    {
        valid = Present(argc - 1, argv);
    }
    else
#endif
    {
        zen::UniquePtr<zen::RHICommandListExecutor> executor = example::CreateExecutor(argc, argv);
        if (executor)
        {
            zen::rc::RenderDevice device(std::move(executor));
            valid = RunFrames(device, nullptr);
        }
    }
    std::puts(valid ? "Completed six frames" : "Frame loop failed");
    return valid ? 0 : 1;
}
