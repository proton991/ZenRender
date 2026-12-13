#include "../Example/ClearTarget.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRender/Runtime/FrameBufferRing.h"
#include "ZenRender/RDG/RDGDebugSnapshot.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>
#include <cstring>

namespace zen::rc
{
namespace
{
using test::fake::DestructionLog;
using test::fake::TestRHI;
using test::fake::TestViewport;

void CheckRejection(RHIExecutionMode mode, bool present)
{
    SCOPED_TRACE(uint32_t(mode));
    SCOPED_TRACE(present);
    DestructionLog destroyed;
    uint64_t       id = 0;
    {
        TestViewport viewport;
        TestRHI*     backend = ZEN_NEW() TestRHI(destroyed);
        RenderDevice device(MakeUnique<RHICommandListExecutor>(backend, mode, 2));
        RHIViewport* surface = present ? &viewport : nullptr;
        device.Init(surface);
        Renderer           renderer(device.GetRDGContext());
        RenderPipeline     pipeline;
        const RenderSource target = pipeline.AddInput<RHITexture*>("target");
        const RenderSource tint   = pipeline.AddInput<Color>("tint");
        ASSERT_TRUE(pipeline.AddFeature<example::ClearTarget>("Background", {{"target", target}, {"tint", tint}}));
        pipeline.results = {{"Background", "color"}};
        ASSERT_TRUE(renderer.Configure(pipeline)) << renderer.GetError();
        const Color        color{};
        const RenderInput  inputs[]{RenderInput::Bind("target", viewport.color), RenderInput::Bind("tint", color)};
        RDGDebugSnapshot   capture;
        const FrameRequest request{&renderer, 5, inputs, surface, &capture};

        if (present)
        {
            viewport.recreationPossible = false;
            device.PrepareFrame(surface);
            EXPECT_EQ(device.DispatchFrame(request), RenderFrameResult::eSuspended);
            device.NextFrame();
            viewport.recreationPossible = true;
        }
        TextureFormat format;
        format.format  = DataFormat::eR8G8B8A8UNORM;
        format.width   = 8;
        format.height  = 8;
        viewport.color = device.CreateTextureColorRT(format, {true}, "TestTarget");
        ASSERT_NE(viewport.color, nullptr);
        id = viewport.color->GetStableId();
        device.PrepareFrame(surface);
        EXPECT_EQ(viewport.resizes, present ? 1u : 0u);

        backend->failSubmissionAt      = 1;
        const RenderFrameResult status = device.DispatchFrame(request);
        if (!present || mode == RHIExecutionMode::eInline)
        {
            EXPECT_EQ(status, RenderFrameResult::eDeclined);
            device.NextFrame();
            device.PrepareFrame(surface);
            EXPECT_EQ(device.DispatchFrame(request), RenderFrameResult::eSubmitted);
            EXPECT_EQ(viewport.presents, present ? 1u : 0u);
            EXPECT_TRUE(capture.accepted);
            EXPECT_TRUE(!capture.passes.empty() && capture.passes.front().view == request.view);
        }
        else
        {
            EXPECT_TRUE(status == RenderFrameResult::eSubmitted || status == RenderFrameResult::eBlocked);
            EXPECT_FALSE(device.PollFrameSubmissions(true));
            EXPECT_EQ(device.DispatchFrame(request), RenderFrameResult::eBlocked);
            EXPECT_EQ(viewport.presents, 0u);
        }
        device.DestroyTexture(viewport.color);
        device.CollectCompletedResources();
        EXPECT_FALSE(destroyed.contains(id));
        viewport.ReleaseForTeardown();
    }
    EXPECT_TRUE(destroyed.contains(id));
}

TEST(RenderDevice, DeclineAllowsRetryAndQueuedRejectionBlocksUntilTeardown)
{
    for (RHIExecutionMode mode : {RHIExecutionMode::eInline, RHIExecutionMode::eThreaded})
    {
        CheckRejection(mode, false);
        CheckRejection(mode, true);
    }
}

TEST(RenderDevice, IndependentDevicesOwnTheirUploadsAndNamedPrograms)
{
    DestructionLog destroyed;
    RenderDevice   first(MakeUnique<RHICommandListExecutor>(ZEN_NEW() TestRHI(destroyed), RHIExecutionMode::eInline, 2));
    first.Init();
    ShaderProgram* program = first.GetShaderProgramManager().CreateShaderProgram("shared");
    ASSERT_TRUE(program->Init());
    const uint64_t  firstShader  = program->GetShader()->GetStableId();
    uint64_t        secondShader = 0;
    RenderGraph     graph(first.GetRDGContext(), "first");
    FrameBufferRing ring;
    uint32_t        data = 1234;
    ASSERT_TRUE(ring.Update(first, &data, sizeof(data), "first"));
    const uint64_t initial  = ring.GetGeneration();
    RHIBuffer*     original = ring.GetBuffer();
    {
        RenderDevice second(MakeUnique<RHICommandListExecutor>(ZEN_NEW() TestRHI(destroyed), RHIExecutionMode::eThreaded, 1));
        second.Init();
        ShaderProgram* other = second.GetShaderProgramManager().CreateShaderProgram("shared");
        ASSERT_TRUE(other->Init());
        secondShader = other->GetShader()->GetStableId();
        // Resolve the name while both programs exist. The graph rejects a foreign shader.
        ASSERT_TRUE(graph.Begin());
        RDGComputePassDesc pass;
        pass.SetShaderProgramName("shared");
        graph.AddComputePass(std::move(pass));
        ASSERT_TRUE(graph.End()) << graph.GetResult().message;
        first.NextFrame();
        EXPECT_EQ(ToIndex(first.GetFrameState().GetFrameSlot()), 1u);
        EXPECT_EQ(second.GetFrameNumber(), 0u);
        ++data;
        ring.MarkDirty(0, sizeof(data));
        ASSERT_TRUE(ring.Update(first, &data, sizeof(data), "first"));
        EXPECT_TRUE(ring.ContainsGeneration(original, initial));
        EXPECT_TRUE(first.GetRDGContext().OwnsResource(*ring.GetBuffer()));
    }
    EXPECT_TRUE(destroyed.contains(secondShader));
    EXPECT_FALSE(destroyed.contains(firstShader));
    ASSERT_TRUE(first.ExecuteRenderGraph(graph)) << graph.GetResult().message;
    first.NextFrame();
    first.WaitForPreviousFrames();
    const test::fake::TestBuffer* latest = static_cast<test::fake::TestBuffer*>(ring.GetBuffer());
    ASSERT_NE(latest, nullptr);
    EXPECT_EQ(std::memcmp(latest->bytes.data(), &data, sizeof(data)), 0);
    ring.Destroy(first);
}
} // namespace
} // namespace zen::rc
