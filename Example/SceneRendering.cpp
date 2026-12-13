#include "Example.h"
#include <ZenRender/Features/CopyTexture.h>
#include <ZenRender/Features/DrawScene.h>
#include <array>
#include <cstdio>
#include <cstring>

namespace
{
using namespace zen;
using namespace zen::rc;
using Image                  = RHIResourcePtr<RHITexture>;
using Buffer                 = RHIResourcePtr<RHIBuffer>;
using Shader                 = RHIResourcePtr<RHIShader>;

constexpr uint32_t   kExtent = 64;
constexpr DataFormat kFormat = DataFormat::eR8G8B8A8UNORM;
using Pixels                 = std::array<uint8_t, kExtent * kExtent * 4>;

struct Vertex
{
    float position[3];
    float uv[2];
    float normal[3];
};
static_assert(sizeof(Vertex) == 32);
constexpr Vertex   kVertices[]{{{-1, -1, 0}, {0, 0}, {0, 0, 1}},
                               {{1, -1, 0}, {1, 0}, {0.6f, 0, 0.8f}},
                               {{1, 1, 0}, {1, 1}, {0.6f, 0, 0.8f}},
                               {{-1, 1, 0}, {0, 1}, {0, 0, 1}}};
constexpr uint16_t kIndices[]{0, 1, 2, 2, 3, 0};
constexpr uint8_t  kChecker[]{240, 40, 30, 255, 20, 180, 220, 255, 20, 180, 220, 255, 240, 40, 30, 255};

Buffer CreateBuffer(RHICommandListExecutor& executor, RHIBufferUsageFlagBits usage, size_t bytes, const void* data)
{
    RHIBufferCreateInfo desc{};
    desc.size         = bytes;
    desc.allocateType = data ? RHIBufferAllocateType::eCPUWriteGPURead : RHIBufferAllocateType::eCPURead;
    desc.usageFlags.SetFlag(usage);
    Buffer buffer = Buffer::Adopt(executor.CreateBuffer(desc));
    if (buffer && data)
    {
        uint8_t* mapped = buffer->Map();
        if (mapped)
        {
            std::memcpy(mapped, data, bytes);
            buffer->Unmap();
        }
        else
        {
            buffer.Reset();
        }
    }
    return buffer;
}

Image CreateImage(RHICommandListExecutor& executor, uint32_t extent, RHITextureUsageFlagBits usage)
{
    RHITextureCreateInfo desc{};
    desc.type  = RHITextureType::e2D;
    desc.width = desc.height = extent;
    desc.format              = kFormat;
    desc.usageFlags.SetFlags(usage, RHITextureUsageFlagBits::eSampled);
    return Image::Adopt(executor.CreateTexture(desc));
}

bool UploadChecker(RHICommandListExecutor& executor, RDGContext& context, RHITexture* image)
{
    const Buffer upload = CreateBuffer(executor, RHIBufferUsageFlagBits::eTransferSrcBuffer, sizeof(kChecker), kChecker);
    RenderGraph  graph(context, "Checker");
    bool         valid = upload && graph.Begin();
    if (valid)
    {
        RHIBufferTextureCopyRegion region{};
        region.textureSubresources.aspect.SetFlag(RHITextureAspectFlagBits::eColor);
        region.textureSize            = {2, 2, 1};
        RDGResourceManager& resources = *graph.GetResourceManager();
        const RDGBuffer     source    = resources.ImportHostWrittenBuffer(upload.Get());
        const RDGTexture    checker   = resources.CreateVersion(resources.ImportTexture(image, RDGImportContents::eUndefined));
        graph.AddTransferPass("Upload").CopyBufferToTexture(source, checker, region);
        valid = graph.End() && example::SubmitAndWait(executor, context, graph);
    }
    return valid;
}

struct Readback
{
    Shader                     shader;
    RHIResourcePtr<RHISampler> sampler;
    Buffer                     buffer;
};

// A final compute pass packs RGBA8 into a host-visible buffer for the example's pixel checks.
class ReadPixels final : public RenderFeature
{
public:
    static RenderFeatureType Type()
    {
        return {"ReadPixels",
                {RenderPort::Texture("color", kFormat), RenderPort::Host<Readback>("output")},
                {RenderPort::Buffer("pixels")},
                {},
                {},
                [](std::span<const RenderParameter>) { return MakeUnique<ReadPixels>(); }};
    }

    bool Build(RenderBuild& build) override
    {
        const Readback*     output    = build.Input<Readback>("output");
        const RDGTexture    color     = build.Texture("color");
        RDGResourceManager& resources = *build.Graph().GetResourceManager();
        RDGTextureDesc      desc;
        bool                valid = output && output->buffer && output->buffer->GetRequiredSize() == sizeof(Pixels)
                                 && resources.GetTextureDesc(color, desc) && desc.texFormat.width == kExtent
                                 && desc.texFormat.height == kExtent;
        if (valid)
        {
            const RDGBuffer pixels =
                resources.CreateVersion(resources.ImportBuffer(output->buffer.Get(), RDGImportContents::eUndefined));
            RDGComputePassDesc pass;
            pass.SetShader(output->shader.Get());
            pass.SetPassTag("ReadPixels");
            pass.BindSampledTexture("renderedImage", output->sampler.Get(), color);
            pass.BindStorageBuffer("Pixels", pixels, RDGContentGuarantee::eFullWrite);
            build.Graph().AddComputePass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) {
                static_assert(kExtent % 8 == 0);
                encoder.Dispatch(kExtent / 8, kExtent / 8, 1);
            });
            valid = build.Output("pixels", pixels);
        }
        return valid;
    }
};

enum class Path
{
    Triangle,
    Textured,
    Forward,
    Deferred
};

bool Compose(RenderPipeline& graph, Path path, RHIShader* geometry, RHIShader* lighting, RHISampler* sampler)
{
    const RenderConnection view{"view", graph.AddInput<SceneView>("scene")};
    const RenderConnection target{"target", graph.AddInput<Image>("target")};
    const RenderSource     output = graph.AddInput<Readback>("output");
    const RenderConnection albedo{"albedo", {"Material", "color"}};
    RenderSource           color{"Geometry", "color"};
    bool                   valid = false;
    if (path == Path::Triangle)
    {
        valid = features::RegisterDrawScene(graph.registry, geometry);
        graph.steps.push_back({"Geometry", "DrawScene", {view, target}});
    }
    else if (graph.AddFeature<features::TextureInput>("Material", {{"image", graph.AddInput<Image>("checker")}}))
    {
        if (path == Path::Deferred)
        {
            valid = features::RegisterSceneGBuffer(graph.registry, geometry, sampler)
                 && features::RegisterSceneLighting(graph.registry, lighting, sampler);
            graph.steps.push_back({"Geometry", "SceneGBuffer", {view, target, albedo}});
            graph.steps.push_back({"Light",
                                   "SceneLighting",
                                   {target, {"baseColor", {"Geometry", "baseColor"}}, {"normal", {"Geometry", "normal"}}}});
            color = {"Light", "color"};
        }
        else
        {
            valid = features::RegisterTexturedScene(graph.registry, geometry, sampler);
            graph.steps.push_back({"Geometry", "TexturedScene", {view, target, albedo}});
        }
    }
    graph.results = {{"Capture", "pixels"}};
    return valid && graph.AddFeature<ReadPixels>("Capture", {{"color", color}, {"output", output}});
}

struct Scene
{
    RHICommandListExecutor& executor;
    RDGContext              context{executor};
    Buffer   vertices = CreateBuffer(executor, RHIBufferUsageFlagBits::eVertexBuffer, sizeof(kVertices), kVertices);
    Buffer   indices  = CreateBuffer(executor, RHIBufferUsageFlagBits::eIndexBuffer, sizeof(kIndices), kIndices);
    Image    checker  = CreateImage(executor, 2, RHITextureUsageFlagBits::eTransferDst);
    Image    target   = CreateImage(executor, kExtent, RHITextureUsageFlagBits::eColorAttachment);
    Readback readback{example::LoadShader(executor, {{RHIShaderStage::eCompute, EXAMPLE_SHADER_DIR "ReadPixels.comp.spv"}}),
                      RHIResourcePtr<RHISampler>::Adopt(executor.CreateSampler({})),
                      CreateBuffer(executor, RHIBufferUsageFlagBits::eStorageBuffer, sizeof(Pixels), nullptr)};

    bool Prepare()
    {
        return context.IsValid() && vertices && indices && target && checker && readback.shader && readback.buffer
            && readback.sampler && UploadChecker(executor, context, checker.Get());
    }

    bool Draw(Path path, const char* fragment, Pixels& pixels)
    {
        const Shader geometry = example::LoadShader(
            executor, {{RHIShaderStage::eVertex, EXAMPLE_SHADER_DIR "Mesh.vert.spv"}, {RHIShaderStage::eFragment, fragment}});
        Shader lighting;
        if (path == Path::Deferred)
        {
            lighting = example::LoadShader(executor, {{RHIShaderStage::eVertex, EXAMPLE_SHADER_DIR "Fullscreen.vert.spv"},
                                                      {RHIShaderStage::eFragment, EXAMPLE_SHADER_DIR "Deferred.frag.spv"}});
        }
        RenderPipeline graph;
        Renderer       renderer(context);
        bool valid = Compose(graph, path, geometry.Get(), lighting.Get(), readback.sampler.Get()) && renderer.Configure(graph)
                  && renderer.AddView(1);
        if (valid)
        {
            const SceneDraw   draw{0, path == Path::Triangle ? 3u : 6u, 0, 4};
            const SceneView   view{vertices.Get(), indices.Get(), DataFormat::eR16UInt, {&draw, 1}};
            const RenderInput inputs[]{RenderInput::Bind("scene", view), RenderInput::Bind("target", target),
                                       RenderInput::Bind("output", readback), RenderInput::Bind("checker", checker)};
            RenderGraph       frame(context, "Scene");
            valid = frame.Begin();
            if (valid)
            {
                // The client owns these uploads, so it also supplies their initial content contracts.
                RDGResourceManager& resources = *frame.GetResourceManager();
                valid = resources.ImportHostWrittenBuffer(vertices.Get()) && resources.ImportHostWrittenBuffer(indices.Get())
                     && (path == Path::Triangle || resources.ImportTexture(checker.Get(), RDGImportContents::eDefined))
                     && graph.inputs.size() <= std::size(inputs) && renderer.Build(frame, 1, {inputs, graph.inputs.size()})
                     && frame.End() && example::SubmitAndWait(executor, context, frame);
            }
            if (!valid)
            {
                std::fprintf(stderr, "Scene graph failed (%s)\n", frame.GetResult().message.c_str());
            }
        }
        const uint8_t* bytes = valid ? readback.buffer->Map() : nullptr;
        if (bytes)
        {
            std::memcpy(pixels.data(), bytes, pixels.size());
            readback.buffer->Unmap();
            std::printf("Rendered %s\n", fragment);
        }
        else
        {
            std::fprintf(stderr, "Failed to render %s (%s)\n", fragment, renderer.GetError().c_str());
        }
        return bytes != nullptr;
    }
};

bool VerifyTriangle(const Pixels& pixels)
{
    uint32_t covered = 0;
    for (size_t i = 3; i < pixels.size(); i += 4)
    {
        covered += pixels[i] == 255;
    }
    const uint32_t half = kExtent * kExtent / 2;
    return covered >= half - kExtent && covered <= half + kExtent;
}

bool VerifyChecker(const Pixels& pixels)
{
    bool valid = true;
    // The viewport may invert Y. The four quadrants must alternate in both axes.
    const bool redFirst = pixels[0] == kChecker[0];
    for (size_t i = 0; i < kExtent * kExtent; ++i)
    {
        const bool   same  = (i % kExtent < kExtent / 2) == (i / kExtent < kExtent / 2);
        const size_t texel = (same == redFirst) ? 0 : 4;
        if (std::memcmp(&pixels[4 * i], &kChecker[texel], 4) != 0)
        {
            std::fprintf(stderr, "Mismatch at pixel %zu (%u,%u,%u)\n", i, pixels[4 * i], pixels[4 * i + 1], pixels[4 * i + 2]);
            valid = false;
            break;
        }
    }
    return valid;
}

bool VerifyLighting(const Pixels& albedo, const Pixels& forward, const Pixels& deferred)
{
    bool valid = true;
    for (size_t i = 0; i < forward.size(); ++i)
    {
        const int delta = int(forward[i]) - int(deferred[i]);
        // Half-precision G-buffer normals can change the final UNORM rounding by one.
        if (delta < -1 || delta > 1 || (i % 4 != 3 && !(forward[i] > 0 && forward[i] < albedo[i])))
        {
            valid = false;
            std::fprintf(stderr, "Mismatch at component %zu (albedo %u, forward %u, deferred %u)\n", i, unsigned(albedo[i]),
                         unsigned(forward[i]), unsigned(deferred[i]));
            break;
        }
    }
    return valid;
}

bool Run(RHICommandListExecutor& executor)
{
    Scene  scene{executor};
    Pixels albedo{}, forward{}, deferred{};
    return scene.Prepare() && scene.Draw(Path::Triangle, EXAMPLE_SHADER_DIR "Triangle.frag.spv", albedo)
        && VerifyTriangle(albedo) && scene.Draw(Path::Textured, EXAMPLE_SHADER_DIR "Textured.frag.spv", albedo)
        && VerifyChecker(albedo) && scene.Draw(Path::Forward, EXAMPLE_SHADER_DIR "Forward.frag.spv", forward)
        && scene.Draw(Path::Deferred, EXAMPLE_SHADER_DIR "GBuffer.frag.spv", deferred)
        && VerifyLighting(albedo, forward, deferred);
}
} // namespace

int main(int argc, char** argv)
{
    zen::UniquePtr<zen::RHICommandListExecutor> executor = example::CreateExecutor(argc, argv);
    const bool                                  success  = executor && Run(*executor);
    std::puts(success ? "Verified triangle, textured mesh, forward and deferred lighting" : "Scene verification failed");
    return success ? 0 : 1;
}
