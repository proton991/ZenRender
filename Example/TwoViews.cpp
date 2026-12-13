#include "Example.h"
#include "ClearTarget.h"
#include <ZenRender/Features/CopyTexture.h>
#include <ZenRender/RDG/RDGDebugSnapshot.h>
#include <cstdio>

namespace
{
using namespace zen;
using namespace zen::rc;
using Image = RHIResourcePtr<RHITexture>;

bool Author(RenderPipeline& graph)
{
    const RenderSource src     = graph.AddInput<RHITexture*>("source");
    const RenderSource tint    = graph.AddInput<Color>("tint");
    const RenderSource dst     = graph.AddInput<Image>("target");
    const RenderSource extra   = graph.AddInput<Image>("extra");
    const RenderSource enabled = graph.AddInput<bool>("enabled");
    const RenderSource first{"First", "color"};
    graph.results = {{"Second", "color"}};
    return graph.AddFeature<example::ClearTarget>("Seed", {{"target", src}, {"tint", tint}})
        && graph.AddFeature<features::CopyTexture>("First", {{"source", {"Seed", "color"}}, {"target", dst}})
        && graph.AddFeature<features::CopyTexture>("Second", {{"source", first}, {"target", extra}}, {}, enabled.port,
                                                   {{"color", first}});
}

bool RunView(RHICommandListExecutor& executor, RDGContext& context, Renderer& renderer, uint64_t view, bool enabled)
{
    RHITextureCreateInfo desc{};
    desc.type   = RHITextureType::e2D;
    desc.format = DataFormat::eR8G8B8A8UNORM;
    desc.width = desc.height = 32;
    desc.usageFlags.SetFlags(RHITextureUsageFlagBits::eTransferSrc, RHITextureUsageFlagBits::eTransferDst);
    const Image       source = Image::Adopt(executor.CreateTexture(desc));
    const Image       target = Image::Adopt(executor.CreateTexture(desc));
    const Image       extra  = Image::Adopt(executor.CreateTexture(desc));
    RHITexture*       image  = source.Get();
    const Color       tint   = view == 1 ? Color{1, 0, 0, 1} : Color{0, 1, 0, 1};
    const RenderInput inputs[]{RenderInput::Bind("source", image), RenderInput::Bind("tint", tint),
                               RenderInput::Bind("target", target), RenderInput::Bind("extra", extra),
                               RenderInput::Bind("enabled", enabled)};
    RDGDebugSnapshot  capture;
    executor.BeginFrame();
    const RDGSubmission submitted = renderer.Render(view, inputs, nullptr, {.capture = &capture});
    executor.EndFrame();
    const bool success = submitted.IsSubmitted() && context.WaitForCompletion(submitted)
                      && capture.passes.size() == (enabled ? 3u : 2u) && capture.passes.back().view == view
                      && capture.passes.back().featureInstance == (enabled ? "Second" : "First");
    if (success)
    {
        std::printf("View %llu produced %zu passes through %s\n", static_cast<unsigned long long>(view), capture.passes.size(),
                    capture.passes.back().featureInstance.c_str());
    }
    return success;
}

bool TwoViews(RHICommandListExecutor& executor)
{
    RDGContext     context(executor);
    Renderer       renderer(context);
    RenderPipeline graph;
    bool           success = Author(graph) && renderer.Configure(graph) && renderer.AddView(1) && renderer.AddView(2)
                          && RunView(executor, context, renderer, 1, true);
    if (success)
    {
        graph.steps.back().inputs.front().source = {{}, "enabled"};
        const bool              rejected         = !renderer.Configure(graph);
        const RenderDiagnostic& error            = renderer.GetDiagnostic();
        std::printf("Edit at %s.%s: %s\n", error.instance.CStr(), error.port.CStr(), error.message.c_str());
        success = rejected && error.instance == NameID("Second") && error.port == NameID("source")
               && RunView(executor, context, renderer, 2, false);
    }
    if (!success)
    {
        std::fprintf(stderr, "Two-view exercise failed (%s)\n", renderer.GetError().c_str());
    }
    return success;
}
} // namespace

int main(int argc, char** argv)
{
    zen::UniquePtr<zen::RHICommandListExecutor> executor = example::CreateExecutor(argc, argv);
    return executor && TwoViews(*executor) ? 0 : 1;
}
