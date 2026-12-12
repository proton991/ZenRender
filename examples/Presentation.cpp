#include "Example.h"
#include <ZenRHI/Vulkan/VulkanSurface.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <cstdio>

namespace
{
using namespace zen;
using namespace zen::rc;

std::span<const char* const> WindowExtensions()
{
    uint32_t           count = 0;
    const char* const* names = SDL_Vulkan_GetInstanceExtensions(&count);
    return {names, count};
}

VkResult MakeSurface(VkInstance instance, void* window, VkSurfaceKHR* surface)
{
    return SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, surface)
             ? VK_SUCCESS
             : VK_ERROR_INITIALIZATION_FAILED;
}

void DrawFullscreen(RDGPassCmdEncoder& encoder)
{
    encoder.Draw(3, 1, 0, 0);
}

RDGGraphicsPassDesc FullscreenPass(NameID name, RHIShader* shader, const TextureFormat& extent, RDGTexture target)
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
    pass.SetRenderArea(0, 0, static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height));
    pass.AddColorOutput(target, RHIRenderTargetLoadOp::eClear);
    return pass;
}

bool PresentGradient(RHICommandListExecutor& executor, RHIViewport& viewport)
{
    RDGContext                context(executor);
    const example::ShaderFile vertex{RHIShaderStage::eVertex, EXAMPLE_SHADER_DIR "Fullscreen.vert.spv"};
    RHIResourcePtr<RHIShader> gradient =
        example::LoadShader(executor, {vertex, {RHIShaderStage::eFragment, EXAMPLE_SHADER_DIR "Gradient.frag.spv"}});
    RHIResourcePtr<RHIShader> composite =
        example::LoadShader(executor, {vertex, {RHIShaderStage::eFragment, EXAMPLE_SHADER_DIR "Composite.frag.spv"}});
    RHIResourcePtr<RHISampler> sampler = RHIResourcePtr<RHISampler>::Adopt(executor.CreateSampler({}));
    bool                       success = false;
    if (context.IsValid() && gradient && composite && sampler)
    {
        RenderGraph graph(context, "Presentation");
        if (graph.Begin())
        {
            RDGTextureDesc desc{};
            desc.name             = "Gradient";
            desc.texFormat.width  = viewport.GetWidth();
            desc.texFormat.height = viewport.GetHeight();
            desc.texFormat.depth  = 1;
            desc.texFormat.format = DataFormat::eR8G8B8A8UNORM;
            desc.usageFlags.SetFlags(RHITextureUsageFlagBits::eColorAttachment, RHITextureUsageFlagBits::eSampled);

            RDGResourceManager& resources = *graph.GetResourceManager();
            const RDGTexture    image     = resources.CreateVersion(resources.CreateTexture(desc));
            const RDGTexture backbuffer = resources.ImportTexture(viewport.GetColorBackBuffer(), RDGImportContents::eUndefined);
            graph.AddGraphicsPass(FullscreenPass("Gradient", gradient.Get(), desc.texFormat, image))
                .RecordPassCommands(DrawFullscreen);
            RDGGraphicsPassDesc pass = FullscreenPass("Composite", composite.Get(), desc.texFormat, backbuffer);
            pass.BindSampledTexture("gradient", sampler.Get(), image);
            graph.AddGraphicsPass(std::move(pass)).RecordPassCommands(DrawFullscreen);
            success = graph.End() && example::SubmitAndWait(executor, context, graph, &viewport);
        }
    }
    return success;
}

bool Render(int argc, char** argv, SDL_Window* window)
{
    RHIDeviceDesc desc;
    desc.surfaceExtensions                     = WindowExtensions;
    UniquePtr<RHICommandListExecutor> executor = example::CreateExecutor(argc, argv, desc);
    const VulkanSurfaceProvider       provider{MakeSurface, nullptr};
    RHIViewport* viewport = executor ? executor->CreateViewport({window, &provider}, 640, 480, true) : nullptr;
    const bool   success  = viewport && viewport->GetColorBackBuffer() && viewport->GetWidth() <= INT32_MAX
                         && viewport->GetHeight() <= INT32_MAX && PresentGradient(*executor, *viewport);
    if (viewport)
    {
        executor->DestroyViewport(viewport);
    }
    return success;
}
} // namespace

int main(int argc, char** argv)
{
    SDL_Window* window  = SDL_Init(SDL_INIT_VIDEO) ? SDL_CreateWindow("ZenRender", 640, 480, SDL_WINDOW_VULKAN) : nullptr;
    const bool  success = window && Render(argc, argv, window);
    if (window)
    {
        SDL_DestroyWindow(window);
    }
    else
    {
        std::fprintf(stderr, "Window creation failed (%s)\n", SDL_GetError());
    }
    SDL_Quit();
    std::puts(success ? "Presented the sampled gradient" : "Presentation failed");
    return success ? 0 : 1;
}
