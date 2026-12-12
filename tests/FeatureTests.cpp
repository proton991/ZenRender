#include "ZenRender/Features/CopyTexture.h"
#include "ZenRender/RDG/RDGDebugSnapshot.h"
#ifdef ZENRENDER_HAS_SCENE
#    include "ZenRender/Features/DrawScene.h"
#endif
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
using Image = RHIResourcePtr<RHITexture>;

struct FeatureDevice
{
    test::fake::DestructionLog log;
    test::fake::TestRHI* const backend = ZEN_NEW() test::fake::TestRHI(log);
    RHICommandListExecutor     executor{backend, RHIExecutionMode::eInline};
    RDGContext                 context{executor};

    Image Texture(RHIFlags<RHITextureUsageFlagBits> usage, uint32_t width = 16, DataFormat format = DataFormat::eR8G8B8A8UNORM)
    {
        RHITextureCreateInfo info{};
        info.width      = width;
        info.height     = 8;
        info.type       = RHITextureType::e2D;
        info.format     = format;
        info.usageFlags = usage;
        return Image::Adopt(executor.CreateTexture(info));
    }

#ifdef ZENRENDER_HAS_SCENE
    RHIResourcePtr<RHIBuffer> Buffer(RHIBufferUsageFlagBits usage, uint64_t bytes)
    {
        RHIBufferCreateInfo info{};
        info.size         = bytes;
        info.allocateType = RHIBufferAllocateType::eGPU;
        info.usageFlags.SetFlag(usage);
        return RHIResourcePtr<RHIBuffer>::Adopt(executor.CreateBuffer(info));
    }

    RHIResourcePtr<RHIShader> Shader()
    {
        RHIShaderCreateInfo info{};
        info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
        const uint8_t module[]{1, 2, 3, 4};
        info.spirv->AppendStageSPIRV(RHIShaderStage::eVertex, module);
        info.spirv->AppendStageSPIRV(RHIShaderStage::eFragment, module);
        RHIShaderGroupInfo& reflection = info.reflection.emplace();
        reflection.vertexBindingStride = 12;
        reflection.vertexInputAttributes.push_back({"position", 0, 0, 0, DataFormat::eR32G32B32SFloat});
        reflection.pushConstants = {"worldToClip", 64, RHIShaderStageFlagBits::eVertex};
        return RHIResourcePtr<RHIShader>::Adopt(executor.CreateShader(info));
    }
#endif
};

TEST(RenderFeatures, NativeAndComposedCopyUseTheSameTargetsAndRegion)
{
    FeatureDevice device;
    const Image   source      = device.Texture(RHITextureUsageFlagBits::eTransferSrc);
    const Image   destination = device.Texture(RHITextureUsageFlagBits::eTransferDst);
    ASSERT_TRUE(source && destination);

    RenderGraph graph(device.context, "Native");
    ASSERT_TRUE(graph.Begin());
    const RDGTexture logical = graph.GetResourceManager()->ImportTexture(source.Get());
    ASSERT_TRUE(features::AddCopyTexturePass(graph, logical, destination.Get(), "write"));
    ASSERT_TRUE(graph.End());
    RDGDebugSnapshot native;
    ASSERT_TRUE(device.context.WaitForCompletion(device.context.Submit(graph, nullptr, {.capture = &native})))
        << graph.GetResult().message;
    ASSERT_EQ(native.passes.size(), 1u);
    test::fake::TestContext& commands =
        native.mode == RDGDebugExecutionMode::Transfer ? device.backend->transfer : device.backend->graphics;
    ASSERT_EQ(commands.imageCopies.size(), 1u);

    RenderFeatureRegistry registry;
    ASSERT_TRUE(features::RegisterTextureInput(registry));
    ASSERT_TRUE(features::RegisterCopyTexture(registry));
    RenderPipeline pipeline;
    pipeline.inputs = {RenderPort::Host<Image>("src"), RenderPort::Host<Image>("dst")};
    // Authoring order is deliberately the reverse of dependency order.
    pipeline.steps   = {{"write", "CopyTexture", {{"source", {"read", "color"}}, {"target", {{}, "dst"}}}},
                        {"read", "TextureInput", {{"image", {{}, "src"}}}}};
    pipeline.results = {{"write", "color"}};
    Renderer renderer(device.context);
    ASSERT_TRUE(renderer.Configure(pipeline, registry)) << renderer.GetError();
    ASSERT_TRUE(renderer.AddView(1));
    Image             target = destination;
    const RenderInput inputs[]{RenderInput::Bind("src", source), RenderInput::Bind("dst", target)};
    RDGDebugSnapshot  composed;
    ASSERT_TRUE(device.context.WaitForCompletion(renderer.Render(1, inputs, nullptr, {.capture = &composed})))
        << renderer.GetError();
    EXPECT_EQ(composed.mode, native.mode);
    ASSERT_EQ(composed.passes.size(), 1u);
    EXPECT_EQ(composed.passes[0].instanceLabel, "write");
    ASSERT_EQ(commands.imageCopies.size(), 2u);
    ASSERT_EQ(commands.imageCopyTextures.size(), 2u);
    EXPECT_EQ(commands.imageCopyTextures[0], commands.imageCopyTextures[1]);
    EXPECT_EQ(commands.imageCopyTextures[1].first, source.Get());
    EXPECT_EQ(commands.imageCopyTextures[1].second, destination.Get());
    EXPECT_EQ(commands.imageCopies[1].size.x, commands.imageCopies[0].size.x);
    EXPECT_EQ(commands.imageCopies[1].size.y, destination->GetHeight());

    const uint32_t submissions = device.backend->submissionAttempts;
    target                     = device.Texture(RHITextureUsageFlagBits::eTransferDst, 8);
    EXPECT_FALSE(renderer.Render(1, inputs).IsSubmitted());
    target = device.Texture(RHITextureUsageFlagBits::eTransferDst, 16, DataFormat::eR8UNORM);
    EXPECT_FALSE(renderer.Render(1, inputs).IsSubmitted());
    target = device.Texture(RHITextureUsageFlagBits::eTransferSrc);
    EXPECT_FALSE(renderer.Render(1, inputs).IsSubmitted());
    target = source;
    EXPECT_FALSE(renderer.Render(1, inputs).IsSubmitted());
    EXPECT_EQ(device.backend->submissionAttempts, submissions);
}

#ifdef ZENRENDER_HAS_SCENE
TEST(RenderFeatures, SceneDrawsAndCopyShareOneGraphAndValidateStreamBounds)
{
    FeatureDevice             device;
    RHIResourcePtr<RHIShader> shader   = device.Shader();
    RHIResourcePtr<RHIBuffer> vertices = device.Buffer(RHIBufferUsageFlagBits::eVertexBuffer, 6 * 12);
    RHIResourcePtr<RHIBuffer> indices  = device.Buffer(RHIBufferUsageFlagBits::eIndexBuffer, 6 * 2);
    const Image target      = device.Texture(RHITextureUsageFlagBits::eColorAttachment | RHITextureUsageFlagBits::eTransferSrc);
    const Image destination = device.Texture(RHITextureUsageFlagBits::eTransferDst);
    ASSERT_TRUE(shader && vertices && indices && target && destination);
    RenderFeatureRegistry registry;
    ASSERT_TRUE(features::RegisterDrawScene(registry, shader.Get()));
    shader.Reset();
    ASSERT_TRUE(features::RegisterCopyTexture(registry));
    RenderPipeline pipeline;
    pipeline.inputs  = {RenderPort::Host<SceneView>("scene"), RenderPort::Host<Image>("intermediate"),
                        RenderPort::Host<Image>("final")};
    pipeline.steps   = {{"geometry", "DrawScene", {{"view", {{}, "scene"}}, {"target", {{}, "intermediate"}}}},
                        {"resolve", "CopyTexture", {{"source", {"geometry", "color"}}, {"target", {{}, "final"}}}}};
    pipeline.results = {{"resolve", "color"}};
    Renderer renderer(device.context);
    ASSERT_TRUE(renderer.Configure(pipeline, registry)) << renderer.GetError();
    ASSERT_TRUE(renderer.AddView(4));

    SceneDraw draws[]{{0, 3, 0, 3}, {3, 3, 3, 3}};
    SceneView view{vertices.Get(), indices.Get(), DataFormat::eR16UInt, draws};
    view.worldToClip[12] = 0.25f;
    const RenderInput inputs[]{RenderInput::Bind("scene", view), RenderInput::Bind("intermediate", target),
                               RenderInput::Bind("final", destination)};
    RDGDebugSnapshot  capture;
    ASSERT_TRUE(device.context.WaitForCompletion(renderer.Render(4, inputs, nullptr, {.capture = &capture})))
        << renderer.GetError();
    ASSERT_EQ(capture.passes.size(), 2u);
    EXPECT_EQ(capture.passes[0].instanceLabel, "geometry");
    EXPECT_EQ(capture.passes[1].instanceLabel, "resolve");
    EXPECT_FALSE(capture.dependencies.empty());
    const test::fake::TestContext& commands = device.backend->graphics;
    ASSERT_EQ(commands.indexedDraws.size(), 2u);
    EXPECT_EQ(commands.indexedDraws[1][0], 3u);
    ASSERT_EQ(commands.pushConstants.size(), 1u);
    ASSERT_EQ(commands.pushConstants[0].size(), sizeof(view.worldToClip));
    EXPECT_EQ(std::memcmp(commands.pushConstants[0].data(), view.worldToClip.data(), sizeof(view.worldToClip)), 0);
    ASSERT_EQ(commands.imageCopyTextures.size(), 1u);
    EXPECT_EQ(commands.imageCopyTextures[0].first, target.Get());
    EXPECT_EQ(commands.imageCopyTextures[0].second, destination.Get());

    draws[1].firstVertex = 4;
    EXPECT_FALSE(renderer.Render(4, inputs).IsSubmitted());
    draws[1].firstVertex = 3;
    draws[1].firstIndex  = UINT32_MAX;
    EXPECT_FALSE(renderer.Render(4, inputs).IsSubmitted());
    EXPECT_EQ(commands.indexedDraws.size(), 2u);
}
#endif
} // namespace
} // namespace zen::rc
