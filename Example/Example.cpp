#include "Example.h"
#include <cstdio>
#include <fstream>
#include <string_view>

namespace example
{
using namespace zen;
using namespace zen::rc;

UniquePtr<RHICommandListExecutor> CreateExecutor(int argc, char** argv, RHIDeviceDesc desc)
{
    UniquePtr<RHICommandListExecutor> executor;
    const std::string_view            option = argc > 1 ? argv[1] : "--threaded";
    if (argc > 2 || (option != "--inline" && option != "--threaded"))
    {
        std::fprintf(stderr, "Expected --inline or --threaded\n");
    }
    else
    {
        desc.SetValidationMode(RHIValidationMode::eRequested);
        RHIResult<DynamicRHI*> backend = CreateRHIChecked(desc);
        if (backend)
        {
            const RHIExecutionMode mode = option == "--inline" ? RHIExecutionMode::eInline : RHIExecutionMode::eThreaded;
            executor                    = MakeUnique<RHICommandListExecutor>(backend.GetValue(), mode);
        }
        else
        {
            const RHIError& error = backend.GetError();
            std::fprintf(stderr, "Device creation failed at %s (%lld)\n", error.operation ? error.operation : "unknown",
                         static_cast<long long>(error.nativeCode));
        }
    }
    return executor;
}

RHIResourcePtr<RHIShader> LoadShader(RHICommandListExecutor& executor, std::initializer_list<ShaderFile> files)
{
    RHIShaderCreateInfo info{};
    info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
    bool valid = true;
    for (const ShaderFile& file : files)
    {
        std::ifstream        input(file.path, std::ios::binary | std::ios::ate);
        const std::streamoff size = input ? static_cast<std::streamoff>(input.tellg()) : 0;
        // These small sample shaders contain only a single entry point each.
        valid = size > 0 && size <= 1024 * 1024 && size % sizeof(uint32_t) == 0;
        if (valid)
        {
            HeapVector<uint8_t> bytes(static_cast<size_t>(size));
            input.seekg(0);
            valid = static_cast<bool>(input.read(reinterpret_cast<char*>(bytes.data()), size));
            if (valid)
            {
                info.spirv->AppendStageSPIRV(file.stage, {bytes.data(), bytes.size()});
                info.stageFlags.SetFlag(RHIShaderStageToFlagBits(file.stage));
            }
        }
        if (!valid)
        {
            std::fprintf(stderr, "Cannot read shader %s\n", file.path);
            break;
        }
    }
    return RHIResourcePtr<RHIShader>::Adopt(valid ? executor.CreateShader(info) : nullptr);
}

bool SubmitAndWait(RHICommandListExecutor& executor, RDGContext& context, RenderGraph& graph, RHIViewport* viewport)
{
    bool success = false;
    executor.BeginFrame();
    RDGSubmission result = context.Submit(graph, viewport);
    if (result.IsSubmitted())
    {
        // Wait() settles native acceptance. The GPU can still be using the resources.
        const RHIBatchResult& batch = result.Wait();
        if (batch.submission == RHISubmissionResult::eSuccess)
        {
            // A queued presentation ends its own frame on the worker.
            if (!viewport || !result.IsQueued())
            {
                executor.EndFrame();
            }
            success = context.WaitForCompletion(result) && (!viewport || batch.presentation.presented);
        }
        else
        {
            std::fprintf(stderr, "Submission failed at %s (%lld)\n", batch.cause.operation ? batch.cause.operation : "unknown",
                         static_cast<long long>(batch.cause.nativeCode));
        }
    }
    else
    {
        std::fprintf(stderr, "Graph was declined (%s)\n", graph.GetResult().message.c_str());
    }
    return success;
}
} // namespace example
