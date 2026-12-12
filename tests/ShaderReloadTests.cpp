#include "ZenRender/Renderer/ReloadableShader.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
using Shader = RHIResourcePtr<RHIShader>;
using Status = PipelinePreparationStatus;

struct ReloadDevice
{
    test::fake::DestructionLog destroyed;
    test::fake::TestRHI*       backend = ZEN_NEW() test::fake::TestRHI(destroyed);
    RHICommandListExecutor     executor;
    RDGContext                 context;

    explicit ReloadDevice(RHIExecutionMode mode = RHIExecutionMode::eInline) : executor(Backend(), mode), context(executor) {}

    test::fake::TestRHI* Backend()
    {
        backend->submissionQueueCapabilities = test::fake::DistinctComputeQueues();
        return backend;
    }

    Shader Compile(uint8_t revision, bool readable = false)
    {
        RHIShaderCreateInfo info;
        info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
        const uint8_t module[]{1, 2, 3, revision};
        info.spirv->AppendStageSPIRV(RHIShaderStage::eCompute, module);
        RHIShaderGroupInfo&         layout = info.reflection.emplace();
        RHIShaderResourceDescriptor storage{};
        storage.name       = "write_buffer";
        storage.type       = RHIShaderResourceType::eStorageBuffer;
        storage.stageFlags = RHIShaderStageFlagBits::eCompute;
        storage.writable   = true;
        storage.readable   = readable;
        layout.SRDTable.emplace_back().push_back(storage);
        return Shader::Adopt(executor.CreateShader(info));
    }
};

TEST(ShaderReload, StaleIncompatibleAndFailedCandidatesPreserveTheActiveShaderAndCache)
{
    ReloadDevice device;
    ReloadDevice other;
    Shader       active        = device.Compile(1);
    Shader       candidate     = device.Compile(2);
    Shader       changedAccess = device.Compile(3, true);
    Shader       foreign       = other.Compile(2);
    ASSERT_TRUE(active && candidate && changedAccess && foreign);
    RHIPipeline* resident = device.context.GetOrCreateComputePipeline(active.Get());
    ASSERT_NE(resident, nullptr);

    PipelinePreparationResult readiness{Status::ePending};
    ReloadableShader program(device.context, active.Get(), [&readiness](RDGContext&, RHIShader*) { return readiness; });
    const uint64_t   first = program.BeginReload();
    EXPECT_EQ(program.TryPublish(first, candidate.Get()).status, Status::ePending);
    const uint64_t second = program.BeginReload();
    EXPECT_EQ(program.TryPublish(first, candidate.Get()).error.code, RHIErrorCode::eCancelled);
    EXPECT_EQ(program.TryPublish(second, changedAccess.Get()).error.code, RHIErrorCode::eUnsupported);
    EXPECT_EQ(program.TryPublish(program.BeginReload(), foreign.Get()).error.code, RHIErrorCode::eInvalidArgument);
    EXPECT_EQ(program.Get(), active.Get());

    const uint64_t third = program.BeginReload();
    EXPECT_EQ(program.TryPublish(third, candidate.Get()).status, Status::ePending);
    // One variant succeeds, then a later required variant reports its native failure.
    RHIPipeline* provisional = device.context.GetOrCreateComputePipeline(candidate.Get());
    ASSERT_NE(provisional, nullptr);
    const uint64_t id = provisional->GetStableId();
    readiness         = {Status::eFailed, MakeRHIError(RHIErrorCode::eOutOfDeviceMemory, "prewarm", __FILE__, __LINE__)};
    readiness.error.nativeCode              = -2;
    const PipelinePreparationResult failure = program.TryPublish(third, candidate.Get());
    EXPECT_EQ(failure.error.code, RHIErrorCode::eOutOfDeviceMemory);
    EXPECT_EQ(failure.error.nativeCode, -2);
    EXPECT_TRUE(device.destroyed.contains(id));
    readiness = {Status::eReady};
    EXPECT_EQ(program.TryPublish(third, candidate.Get()).error.code, RHIErrorCode::eCancelled);
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(program.Get()), resident);
    EXPECT_EQ(program.Get(), active.Get());
}

TEST(ShaderReload, PublishingDuringHandoffRetiresOnlyTheOldShaderAfterCompletion)
{
    test::fake::RHISubmissionGate gate;
    ReloadDevice                  device(RHIExecutionMode::eThreaded);
    Shader                        active    = device.Compile(1);
    Shader                        candidate = device.Compile(2);
    Shader                        unrelated = device.Compile(3);
    ASSERT_TRUE(active && candidate && unrelated);
    ReloadableShader program(device.context, active.Get());
    RHIPipeline*     old       = device.context.GetOrCreateComputePipeline(active.Get());
    RHIPipeline*     next      = device.context.GetOrCreateComputePipeline(candidate.Get());
    RHIPipeline*     preserved = device.context.GetOrCreateComputePipeline(unrelated.Get());
    ASSERT_TRUE(old && next && preserved);
    const uint64_t oldId = old->GetStableId();
    active.Reset();

    RHIBufferCreateInfo info{};
    info.size         = 64;
    info.allocateType = RHIBufferAllocateType::eGPU;
    info.usageFlags.SetFlag(RHIBufferUsageFlagBits::eStorageBuffer);
    RHIResourcePtr<RHIBuffer> buffer = RHIResourcePtr<RHIBuffer>::Adopt(device.executor.CreateBuffer(info));
    ASSERT_TRUE(buffer);
    RenderGraph graph(device.context, "Reload");
    ASSERT_TRUE(graph.Begin());
    RDGComputePassDesc pass;
    pass.SetPassTag("Writer");
    pass.SetShader(program.Get());
    pass.BindStorageBuffer("write_buffer",
                           graph.GetResourceManager()->ImportBuffer(buffer.Get(), RDGImportContents::eUndefined),
                           RDGContentGuarantee::eFullWrite);
    graph.AddComputePass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) { encoder.Dispatch(1, 1, 1); });
    ASSERT_TRUE(graph.End());
    device.executor.FlushRHIThread();
    device.backend->beforeSubmission = std::bind_front(&test::fake::RHISubmissionGate::OnSubmission, &gate);
    const RDGSubmission submitted    = device.context.Submit(graph);
    EXPECT_TRUE(submitted.IsQueued()) << graph.GetResult().message;
    EXPECT_EQ(gate.entered.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_TRUE(graph.Reset());
    EXPECT_EQ(program.TryPublish(program.BeginReload(), candidate.Get()).status, Status::eReady);
    EXPECT_EQ(program.Get(), candidate.Get());
    EXPECT_FALSE(device.destroyed.contains(oldId));
    gate.Open();
    ASSERT_TRUE(device.context.WaitForCompletion(submitted));
    device.executor.FlushRHIThread();
    EXPECT_TRUE(gate.releasedInTime);
    EXPECT_TRUE(device.destroyed.contains(oldId));
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(program.Get()), next);
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(unrelated.Get()), preserved);
    EXPECT_EQ(device.backend->deviceIdleWaits, 0u);
}

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
TEST(ShaderReload, AsyncVariantFailureCannotPublishOrInvalidateWorkingPipelines)
{
    ReloadDevice device(RHIExecutionMode::eThreaded);
    Shader       active    = device.Compile(1);
    Shader       candidate = device.Compile(2);
    ASSERT_TRUE(active && candidate);
    RHIPipeline* original = device.context.GetOrCreateComputePipeline(active.Get());
    ASSERT_NE(original, nullptr);
    ReloadableShader program(device.context, active.Get(), [](RDGContext& context, RHIShader* shader) {
        return context.TryPreparePipeline(RHIComputePipelineCreateInfo{shader});
    });
    device.executor.FlushRHIThread();
    device.backend->failPipelineCreationAt = device.backend->pipelineCount + 1;
    const uint64_t            generation   = program.BeginReload();
    PipelinePreparationResult result       = program.TryPublish(generation, candidate.Get());
    if (result.status == Status::ePending)
    {
        device.executor.FlushRHIThread();
        result = program.TryPublish(generation, candidate.Get());
    }
    EXPECT_EQ(result.status, Status::eFailed);
    EXPECT_TRUE(result.error.IsFailure());
    EXPECT_EQ(program.Get(), active.Get());
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(active.Get()), original);
}
#endif
} // namespace
} // namespace zen::rc
