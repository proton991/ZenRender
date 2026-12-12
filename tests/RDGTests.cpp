#include "ZenRender/RDG/RDGContext.h"
#include "ZenRender/RDG/RDGDebugSnapshot.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
constexpr uint64_t kBytes = 64;

struct GraphDevice
{
    test::fake::DestructionLog destroyed;
    test::fake::TestRHI* const backend = CreateBackend(destroyed);
    RHICommandListExecutor     executor;
    RDGContext                 context;

    explicit GraphDevice(RHIExecutionMode mode = RHIExecutionMode::eInline) : executor(backend, mode), context(executor) {}

    static test::fake::TestRHI* CreateBackend(test::fake::DestructionLog& log)
    {
        test::fake::TestRHI* rhi         = ZEN_NEW() test::fake::TestRHI(log);
        rhi->submissionQueueCapabilities = test::fake::DistinctComputeQueues();
        return rhi;
    }

    RHIResourcePtr<RHIShader> CreateWriterShader()
    {
        // TestSupport supplies a write-only storage binding for synthetic modules.
        RHIShaderCreateInfo info;
        info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
        const uint8_t module[]{1, 2, 3, 4};
        info.spirv->AppendStageSPIRV(RHIShaderStage::eCompute, module);
        return RHIResourcePtr<RHIShader>::Adopt(executor.CreateShader(info));
    }

    RHIResourcePtr<RHIBuffer> CreateReadback()
    {
        RHIBufferCreateInfo info{};
        info.size         = kBytes;
        info.allocateType = RHIBufferAllocateType::eCPURead;
        info.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
        return RHIResourcePtr<RHIBuffer>::Adopt(executor.CreateBuffer(info));
    }
};

RDGBuffer AddWriter(RenderGraph& graph, RHIShader* shader)
{
    RDGBufferDesc desc{"Pattern", kBytes};
    desc.usageFlags.SetFlags(RHIBufferUsageFlagBits::eStorageBuffer, RHIBufferUsageFlagBits::eTransferSrcBuffer);
    RDGResourceManager& resources = *graph.GetResourceManager();
    const RDGBuffer     written   = resources.CreateVersion(resources.CreateBuffer(desc));
    RDGComputePassDesc  pass;
    pass.SetShader(shader);
    pass.SetPassTag("WritePattern");
    pass.allowCulling = true;
    pass.BindStorageBuffer("write_buffer", written, RDGContentGuarantee::eFullWrite);
    graph.AddComputePass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) { encoder.Dispatch(1, 1, 1); });
    return written;
}

TEST(RDGPassCmdEncoder, NullCommandListReportsLifecycleErrorWithoutRecording)
{
    RDGPassCmdEncoder encoder(nullptr, nullptr);
    EXPECT_EQ(encoder.GetResult().code, RDGErrorCode::eLifecycle);
    encoder.Draw(3, 1);
    encoder.Dispatch(1, 1, 1);
    encoder.CopyBuffer(nullptr, nullptr, {0, 0, 4});
    encoder.SetPushConstants(uint32_t(1));
    EXPECT_EQ(encoder.GetResult().code, RDGErrorCode::eLifecycle);
}

TEST(RenderGraph, NamedAttachmentsPreserveBuildAndVersionIdentity)
{
    GraphDevice         device;
    RHIShaderCreateInfo info;
    info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
    const uint8_t module[]{1, 2, 3, 4};
    info.spirv->AppendStageSPIRV(RHIShaderStage::eVertex, module);
    info.spirv->AppendStageSPIRV(RHIShaderStage::eFragment, module);
    const RHIResourcePtr<RHIShader> shader = RHIResourcePtr<RHIShader>::Adopt(device.executor.CreateShader(info));
    RenderGraph                     graph(device.context, "Attachments");
    ASSERT_TRUE(graph.Begin());
    RDGGraphicsPassDesc pass;
    pass.SetShader(shader.Get());
    pass.SetPassTag("Geometry");
    pass.SetRenderArea(0, 0, 8, 8);
    pass.AddColorOutput(DataFormat::eR8G8B8A8UNORM, 8, 8, "Albedo");
    pass.AddDepthStencilOutput(DataFormat::eD32SFloat, 8, 8, "Depth");
    graph.AddGraphicsPass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) { encoder.Draw(3, 1); });
    RDGExtractedTexture color = graph.GetResourceManager()->QueueTextureExtraction(graph.GetAttachment("Albedo"));
    RDGExtractedTexture depth = graph.GetResourceManager()->QueueTextureExtraction(graph.GetAttachment("Depth"));
    ASSERT_TRUE(graph.End()) << graph.GetResult().message;
    ASSERT_TRUE(device.context.WaitForCompletion(device.context.Submit(graph))) << graph.GetResult().message;
    ASSERT_TRUE(color && depth);
    EXPECT_EQ(color.Get()->GetFormat(), DataFormat::eR8G8B8A8UNORM);
    EXPECT_EQ(depth.Get()->GetFormat(), DataFormat::eD32SFloat);

    ASSERT_TRUE(graph.Begin());
    EXPECT_FALSE(graph.GetAttachment("Albedo"));
    EXPECT_EQ(graph.GetResult().code, RDGErrorCode::eBinding);

    // Consecutive raw writes to one imported attachment share its logical handle.
    ASSERT_TRUE(graph.Begin());
    RDGGraphicsPassDesc overlay;
    overlay.SetShader(shader.Get());
    overlay.SetRenderArea(0, 0, 8, 8);
    overlay.AddColorOutput(color.Get());
    overlay.colorOutputs[0].tag = "Shared";
    overlay.SetPassTag("Scene");
    graph.AddGraphicsPass(overlay);
    const RDGTexture imported = graph.GetAttachment("Shared");
    overlay.SetPassTag("Overlay");
    graph.AddGraphicsPass(std::move(overlay));
    ASSERT_TRUE(graph.GetResult()) << graph.GetResult().message;
    EXPECT_EQ(graph.GetAttachment("Shared"), imported);
    ASSERT_TRUE(graph.End());

    ASSERT_TRUE(graph.Begin());
    RDGResourceManager& resources = *graph.GetResourceManager();
    const RDGTexture    written   = resources.CreateVersion(resources.ImportTexture(color.Get()));
    RDGGraphicsPassDesc versioned;
    versioned.SetShader(shader.Get());
    versioned.SetRenderArea(0, 0, 8, 8);
    versioned.SetPassTag("Explicit");
    versioned.AddColorOutput(written);
    versioned.colorOutputs[0].tag = "Shared";
    graph.AddGraphicsPass(std::move(versioned));
    EXPECT_EQ(graph.GetAttachment("Shared"), written);
    graph.AddTransferPass("Automatic").ClearTexture(color.Get(), {});
    EXPECT_FALSE(graph.End());
    EXPECT_EQ(graph.GetResult().code, RDGErrorCode::eVersion);
}

TEST(RDGContext, ImportedCopyKeepsAnOtherwiseDeadWriterAndReusesTheWarmPipeline)
{
    GraphDevice               device;
    RHIResourcePtr<RHIShader> shader = device.CreateWriterShader();
    ASSERT_TRUE(shader);
    RenderGraph graph(device.context, "Readback");
    ASSERT_TRUE(graph.Begin());
    AddWriter(graph, shader.Get());
    ASSERT_TRUE(graph.End());
    ASSERT_TRUE(device.context.Submit(graph).IsSubmitted()) << graph.GetResult().message;
    EXPECT_EQ(graph.GetCompileStats().culledPassCount, 1u);
    EXPECT_EQ(device.backend->bufferCreations, 0u);
    EXPECT_EQ(device.backend->pipelineCount, 0u);
    EXPECT_EQ(device.backend->graphics.dispatchCount, 0u);

    RHIResourcePtr<RHIBuffer> output = device.CreateReadback();
    ASSERT_TRUE(output);
    ASSERT_NE(device.context.GetOrCreateComputePipeline(shader.Get()), nullptr);
    ASSERT_TRUE(graph.Begin());
    const RDGBuffer written  = AddWriter(graph, shader.Get());
    const RDGBuffer imported = graph.GetResourceManager()->ImportBuffer(output.Get(), RDGImportContents::eUndefined);
    graph.AddTransferPass("CopyResult").CopyBuffer(written, imported, {0, 0, kBytes});
    ASSERT_TRUE(graph.End());
    RDGDebugSnapshot    snapshot;
    const RDGSubmission live = device.context.Submit(graph, nullptr, {.capture = &snapshot});
    ASSERT_TRUE(device.context.WaitForCompletion(live)) << graph.GetResult().message;
    ASSERT_EQ(snapshot.passes.size(), 2u);
    EXPECT_EQ(snapshot.passes[0].retention, RDGRetention::eDependency);
    EXPECT_EQ(snapshot.passes[0].retainedBy, snapshot.passes[1].id);
    EXPECT_EQ(snapshot.passes[1].retention, RDGRetention::eImportedWrite);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
    EXPECT_EQ(device.backend->graphics.dispatchCount, 1u);
    ASSERT_EQ(device.backend->graphics.bufferCopyDestinations.size(), 1u);
    EXPECT_EQ(device.backend->graphics.bufferCopyDestinations[0], output.Get());
    EXPECT_EQ(device.backend->deviceIdleWaits, 0u);
}

bool DeclareExtraction(RenderGraph& graph, RHIShader* shader, RDGExtractedBuffer& output)
{
    bool valid = graph.Begin();
    if (valid)
    {
        output = graph.GetResourceManager()->QueueBufferExtraction(AddWriter(graph, shader));
        valid  = graph.End();
    }
    return valid;
}

TEST(RDGContext, DeclineWithholdsExtractionAcrossRebuildAndRetry)
{
    GraphDevice               device;
    RHIResourcePtr<RHIShader> shader = device.CreateWriterShader();
    ASSERT_TRUE(shader);
    RenderGraph        graph(device.context, "Retry");
    RDGExtractedBuffer original;
    ASSERT_TRUE(DeclareExtraction(graph, shader.Get(), original));
    device.backend->failSubmissionAt = 1;
    const RDGSubmission declined     = device.context.Submit(graph);
    EXPECT_EQ(declined.GetStatus(), RDGSubmissionStatus::eDeclined);
    EXPECT_FALSE(original);
    EXPECT_FALSE(device.context.WaitForCompletion(declined));
    RDGExtractedBuffer extraction;
    ASSERT_TRUE(DeclareExtraction(graph, shader.Get(), extraction));
    const RDGSubmission retry = device.context.Submit(graph);
    ASSERT_TRUE(device.context.WaitForCompletion(retry)) << graph.GetResult().message;
    EXPECT_FALSE(original);
    EXPECT_TRUE(extraction);
    EXPECT_EQ(device.backend->graphics.dispatchCount, 1u);
}

TEST(RDGContext, ThreadedHandoffSurvivesResetAndPublishesOnlyOnNativeAcceptance)
{
    for (bool reject : {false, true})
    {
        SCOPED_TRACE(reject);
        test::fake::RHISubmissionGate gate;
        GraphDevice                   device(RHIExecutionMode::eThreaded);
        RHIResourcePtr<RHIShader>     shader = device.CreateWriterShader();
        ASSERT_TRUE(shader);
        RenderGraph        graph(device.context, "DeferredExtraction");
        RDGExtractedBuffer extraction;
        ASSERT_TRUE(DeclareExtraction(graph, shader.Get(), extraction));
        device.executor.FlushRHIThread();
        device.backend->failSubmissionAt = reject ? 1 : 0;
        device.backend->beforeSubmission = std::bind_front(&test::fake::RHISubmissionGate::OnSubmission, &gate);
        const RDGSubmission submitted    = device.context.Submit(graph);
        EXPECT_EQ(gate.entered.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(submitted.IsQueued());
        ResourceRetirement retirement = submitted.Retirement();
        EXPECT_FALSE(retirement.Resolve());
        EXPECT_TRUE(graph.Reset());
        EXPECT_FALSE(extraction);
        gate.Open();

        ASSERT_TRUE(submitted.IsSubmitted());
        const RHIBatchResult& batch = submitted.Wait();
        EXPECT_TRUE(gate.releasedInTime);
        EXPECT_EQ(batch.submission, reject ? RHISubmissionResult::eRejected : RHISubmissionResult::eSuccess);
        EXPECT_EQ(device.context.Poll(), !reject);
        EXPECT_EQ(bool(extraction), !reject);
        if (!reject)
        {
            EXPECT_FALSE(retirement.IsCompleteAt(device.executor.GetCachedCompletedSerials()));
            EXPECT_TRUE(device.context.WaitForCompletion(submitted));
            EXPECT_TRUE(retirement.IsCompleteAt(device.executor.GetCachedCompletedSerials()));
        }
        else
        {
            EXPECT_TRUE(device.context.AreSubmissionsBlocked());
            EXPECT_FALSE(device.context.WaitForCompletion(submitted));
        }
    }
}

TEST(RDGContext, ExclusiveRegistrationAndDeviceOwnershipAreCheckedBeforeSubmission)
{
    GraphDevice owner;
    GraphDevice other;
    {
        RDGContext duplicate(owner.executor);
        EXPECT_FALSE(duplicate.IsValid());
    }
    RHIResourcePtr<RHIBuffer> output = owner.CreateReadback();
    ASSERT_TRUE(output);
    RenderGraph foreign(other.context, "ForeignImport");
    ASSERT_TRUE(foreign.Begin());
    EXPECT_FALSE(foreign.GetResourceManager()->ImportBuffer(output.Get()));
    EXPECT_FALSE(foreign.End());

    RenderGraph graph(owner.context, "WrongContext");
    ASSERT_TRUE(graph.Begin());
    ASSERT_TRUE(graph.End());
    EXPECT_FALSE(other.context.Submit(graph).IsSubmitted());
    EXPECT_EQ(other.backend->submissionAttempts, 0u);
    ASSERT_TRUE(graph.Begin());
    ASSERT_TRUE(graph.End());
    EXPECT_TRUE(owner.context.Submit(graph).IsSubmitted());
}
} // namespace
} // namespace zen::rc
