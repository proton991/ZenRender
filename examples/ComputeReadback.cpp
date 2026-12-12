#include "Example.h"
#include <cstdio>
#include <cstring>

namespace
{
using namespace zen;
using namespace zen::rc;

constexpr uint32_t kElementCount = 256;
constexpr uint32_t kGroupSize    = 64; // WritePattern.comp
constexpr uint64_t kBytes        = kElementCount * sizeof(uint32_t);
static_assert(kElementCount % kGroupSize == 0);

bool VerifyPattern(RHIBuffer& readback)
{
    const uint8_t* bytes   = readback.Map();
    bool           success = bytes != nullptr;
    if (bytes)
    {
        for (uint32_t i = 0; i < kElementCount; ++i)
        {
            uint32_t value{};
            std::memcpy(&value, bytes + i * sizeof(value), sizeof(value));
            const uint32_t expected = 17 * i + 3;
            if (value != expected)
            {
                std::fprintf(stderr, "Readback element %u was %u, expected %u\n", i, value, expected);
                success = false;
                break;
            }
        }
        readback.Unmap();
    }
    return success;
}

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
bool PreparePattern(RDGContext& context, const RHIComputePipelineCreateInfo& recipe)
{
    const PipelinePreparationStatus status = context.TryPreparePipeline(recipe).status;
    return status == PipelinePreparationStatus::ePending || status == PipelinePreparationStatus::eReady;
}
#endif

bool ComputeReadback(RHICommandListExecutor& executor)
{
    RDGContext                context(executor);
    RHIResourcePtr<RHIShader> shader =
        example::LoadShader(executor, {{RHIShaderStage::eCompute, EXAMPLE_SHADER_DIR "WritePattern.comp.spv"}});
    bool prepared = context.IsValid() && shader;
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    const RHIComputePipelineCreateInfo recipe{shader.Get()};
    prepared = prepared && PreparePattern(context, recipe);
    if (prepared)
    {
        // Simulate discarding a prepared variant before it sees any recorded work.
        context.InvalidateShaderPipelines(*shader);
        prepared = PreparePattern(context, recipe);
    }
#endif
    RHIBufferCreateInfo desc{};
    desc.allocateType = RHIBufferAllocateType::eCPURead;
    desc.size         = kBytes;
    desc.usageFlags.SetFlag(RHIBufferUsageFlagBits::eTransferDstBuffer);
    RHIResourcePtr<RHIBuffer> readback = RHIResourcePtr<RHIBuffer>::Adopt(executor.CreateBuffer(desc));

#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    // The synchronous buffer factory followed preparation on the ordered worker.
    prepared = prepared && context.TryPreparePipeline(recipe).status == PipelinePreparationStatus::eReady;
    const PipelineCacheMetrics before = context.GetPipelineCacheMetrics();
#endif
    bool success = false;
    if (prepared && readback)
    {
        RenderGraph graph(context, "ComputeReadback");
        if (graph.Begin())
        {
            RDGResourceManager& resources = *graph.GetResourceManager();
            RDGBufferDesc       pattern{"Pattern", kBytes};
            pattern.usageFlags.SetFlags(RHIBufferUsageFlagBits::eStorageBuffer, RHIBufferUsageFlagBits::eTransferSrcBuffer);
            const RDGBuffer written = resources.CreateVersion(resources.CreateBuffer(pattern));
            const RDGBuffer output  = resources.ImportBuffer(readback.Get(), RDGImportContents::eUndefined);

            RDGComputePassDesc pass;
            pass.SetPassTag("WritePattern");
            pass.SetShader(shader.Get());
            pass.allowCulling = true;
            pass.BindStorageBuffer("Pattern", written, RDGContentGuarantee::eFullWrite);
            graph.AddComputePass(std::move(pass)).RecordPassCommands([](RDGPassCmdEncoder& encoder) {
                encoder.Dispatch(kElementCount / kGroupSize, 1, 1);
            });
            graph.AddTransferPass("CopyResult").CopyBuffer(written, output, {0, 0, kBytes});
            success = graph.End() && example::SubmitAndWait(executor, context, graph) && VerifyPattern(*readback);
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
            const PipelineCacheMetrics live = context.GetPipelineCacheMetrics().Since(before);
            success                         = success && live.hits != 0 && live.creations == 0;
#endif
        }
    }
    return success;
}
} // namespace

int main(int argc, char** argv)
{
    zen::UniquePtr<zen::RHICommandListExecutor> executor = example::CreateExecutor(argc, argv);
    const bool                                  success  = executor && ComputeReadback(*executor);
    std::puts(success ? "Verified the GPU pattern" : "Compute readback failed");
    return success ? 0 : 1;
}
