#include "ZenRender/RDG/RDGContext.h"
#include "ZenRender/Pipeline/PipelineBatch.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
using Status = PipelinePreparationStatus;

struct PipelineDevice
{
    explicit PipelineDevice(RHIExecutionMode mode = RHIExecutionMode::eThreaded) : executor(backend, mode), context(executor) {}
    ~PipelineDevice()
    {
        gate.Open();
    }

    bool HoldWorker()
    {
        return executor.GetRuntime().thread.Dispatch([this] { gate.OnSubmission(); })
            && gate.entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    }

    test::fake::RHISubmissionGate gate;
    test::fake::DestructionLog    destroyed;
    test::fake::TestRHI*          backend{ZEN_NEW() test::fake::TestRHI(destroyed)};
    RHICommandListExecutor        executor;
    RDGContext                    context;
    RHIResourcePtr<RHIShader>     shader{RHIResourcePtr<RHIShader>::Adopt(executor.CreateShader({}))};
};

TEST(PipelinePreparation, RepeatedPollAndLiveUseJoinOneJob)
{
    PipelineDevice                     device;
    const RHIComputePipelineCreateInfo info{device.shader.Get()};
    ASSERT_TRUE(device.HoldWorker());
    EXPECT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    EXPECT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    device.gate.Open();
    RHIPipeline* pipeline = device.context.GetOrCreateComputePipeline(info.pShader);
    ASSERT_NE(pipeline, nullptr);
    EXPECT_EQ(device.context.TryPreparePipeline(info).status, Status::eReady);
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(info.pShader), pipeline);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
    EXPECT_EQ(device.context.GetPipelineCacheMetrics().creations, 1u);
}

TEST(PipelinePreparation, BatchDeduplicatesStockAndViewAndYieldsAtCapacity)
{
    PipelineDevice device;
    ASSERT_TRUE(device.HoldWorker());
    PipelineBatch      batch;
    RHIRenderingLayout layout;
    layout.SetRenderArea(0, 0, 512, 256);
    RHIGfxPipelineCreateInfo info{device.shader.Get(), {}, &layout};
    for (uint32_t i = 0; i < 33; ++i)
    {
        info.states.rasterizationState.lineWidth = float(i + 1);
        batch.Add(info);
    }
    batch.MarkStock();
    batch.Add(info, {}, false);
    const PipelineProgress progress = batch.Poll(device.context, 32, 64);
    EXPECT_EQ(progress.total, 33u);
    EXPECT_EQ(progress.pending, 32u);
    EXPECT_FALSE(progress.RequiredReady());
    device.gate.Open();
    device.executor.FlushRHIThread();
    batch.Poll(device.context, 32, 64);
    device.executor.FlushRHIThread();
    const PipelineProgress complete = batch.Poll(device.context, 32, 64);
    EXPECT_TRUE(complete.RequiredReady());
    EXPECT_EQ(complete.stockReady, 1u);
    EXPECT_EQ(device.backend->pipelineCount, 33u);
}

TEST(PipelinePreparation, InlineGraphicsAndRayTracingShareLiveKeys)
{
    PipelineDevice     device(RHIExecutionMode::eInline);
    RHIRenderingLayout layout;
    layout.SetRenderArea(2, 4, 512, 256);
    RHIGfxPipelineCreateInfo                        graphics{device.shader.Get(), {}, &layout};
    HashMap<uint32_t, RHIShaderSpecializationValue> constants{{17, 42u}, {3, 1.5f}};
    ASSERT_EQ(device.context.TryPreparePipeline(graphics, constants).status, Status::eReady);
    const HashMap<uint32_t, RHIShaderSpecializationValue> reordered{{3, 1.5f}, {17, 42u}};
    RHIPipeline* first = device.context.GetOrCreateGfxPipeline(graphics.states, graphics.pShader, &layout, reordered);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->GetShader()->GetCreateInfo().specializationConstants.size(), 2u);
    constants[17] = 2u;
    ASSERT_EQ(device.context.TryPreparePipeline(graphics, constants).status, Status::eReady);
    EXPECT_NE(first, device.context.GetOrCreateGfxPipeline(graphics.states, graphics.pShader, &layout, constants));
    // Translate without changing the extent. The previous ready entry must not mask the new preparation.
    layout.SetRenderArea(8, 16, 512, 256);
    ASSERT_EQ(device.context.TryPreparePipeline(graphics, reordered).status, Status::eReady);
    EXPECT_EQ(device.backend->pipelineCount, 3u);
    EXPECT_NE(first, device.context.GetOrCreateGfxPipeline(graphics.states, graphics.pShader, &layout, reordered));
    layout.renderArea = Rect2<int>(INT32_MIN, INT32_MAX, 0, 16);
    EXPECT_EQ(device.context.TryPreparePipeline(graphics, reordered).error.code, RHIErrorCode::eInvalidArgument);
    EXPECT_EQ(device.context.GetOrCreateGfxPipeline(graphics.states, graphics.pShader, &layout, reordered), nullptr);

    RHIShaderCreateInfo shaderInfo;
    shaderInfo.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
    const uint8_t code[]{1, 2, 3, 4};
    shaderInfo.spirv->AppendStageSPIRV(RHIShaderStage::eRayGeneration, code);
    RHIResourcePtr<RHIShader>       shader = RHIResourcePtr<RHIShader>::Adopt(device.executor.CreateShader(shaderInfo));
    RHIRayTracingPipelineCreateInfo rays;
    rays.pShader = shader.Get();
    rays.groups.push_back({RHIRayTracingShaderGroupType::eRayGeneration, 0});
    ASSERT_EQ(device.context.TryPreparePipeline(rays).status, Status::eReady);
    EXPECT_NE(device.context.GetOrCreateRayTracingPipeline(rays), nullptr);
    EXPECT_EQ(device.backend->pipelineCount, 4u);
}

TEST(PipelinePreparation, FailedJobAllowsImmediateDemandRetry)
{
    PipelineDevice                     device;
    const RHIComputePipelineCreateInfo info{device.shader.Get()};
    device.backend->failPipelineCreationAt = 1;
    ASSERT_TRUE(device.HoldWorker());
    ASSERT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    device.gate.Open();
    EXPECT_NE(device.context.GetOrCreateComputePipeline(info.pShader), nullptr);
    EXPECT_EQ(device.backend->pipelineCount, 2u);
    device.context.InvalidateShaderPipelines(*device.shader);
    device.backend->failPipelineCreationAt = 3;
    PipelinePreparationResult prepared     = device.context.TryPreparePipeline(info);
    if (prepared.status == Status::ePending)
    {
        device.executor.FlushRHIThread();
        prepared = device.context.TryPreparePipeline(info);
    }
    EXPECT_EQ(prepared.status, Status::eFailed);
    EXPECT_STREQ(prepared.error.operation, "CreateComputePipeline");
    EXPECT_NE(device.context.GetOrCreateComputePipeline(info.pShader), nullptr);
    EXPECT_EQ(device.backend->pipelineCount, 4u);
}

TEST(PipelinePreparation, CancellingCandidateLeavesActiveShaderAndOtherVariantsIntact)
{
    PipelineDevice                     device;
    RHIResourcePtr<RHIShader>          candidate = RHIResourcePtr<RHIShader>::Adopt(device.executor.CreateShader({}));
    const RHIComputePipelineCreateInfo info{candidate.Get()};
    RHIPipeline*                       active = device.context.GetOrCreateComputePipeline(device.shader.Get());
    ASSERT_NE(active, nullptr);
    ASSERT_TRUE(device.HoldWorker());
    ASSERT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    device.context.InvalidateShaderPipelines(*candidate);
    device.gate.Open();
    device.executor.FlushRHIThread();
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(device.shader.Get()), active);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
    ASSERT_NE(device.context.GetOrCreateComputePipeline(candidate.Get()), nullptr);
    device.context.InvalidateShaderPipelines(*candidate);
    EXPECT_EQ(device.context.GetOrCreateComputePipeline(device.shader.Get()), active);
    EXPECT_NE(device.context.GetOrCreateComputePipeline(candidate.Get()), nullptr);
    EXPECT_EQ(device.backend->pipelineCount, 3u);
}

TEST(PipelinePreparation, FullPendingSetDefersNewKeysAndInvalidationClearsSlots)
{
    PipelineDevice device;
    ASSERT_TRUE(device.HoldWorker());
    RHIRenderingLayout layout;
    layout.SetRenderArea(0, 0, 512, 256);
    RHIGfxPipelineCreateInfo  info{device.shader.Get(), {}, &layout};
    PipelinePreparationResult result;
    for (uint32_t index = 0; index < 128; ++index)
    {
        info.states.rasterizationState.lineWidth = static_cast<float>(index + 1);
        result                                   = device.context.TryPreparePipeline(info);
        if (result.status != Status::ePending)
        {
            break;
        }
    }
    ASSERT_EQ(result.status, Status::eBusy);
    info.states.rasterizationState.lineWidth = 1;
    EXPECT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    device.context.InvalidatePipelines();
    ASSERT_EQ(device.context.TryPreparePipeline(info).status, Status::ePending);
    device.gate.Open();
    device.executor.FlushRHIThread();
    EXPECT_EQ(device.context.TryPreparePipeline(info).status, Status::eReady);
    EXPECT_EQ(device.backend->pipelineCount, 1u);
}
} // namespace
} // namespace zen::rc
