#pragma once

#include <ZenRHI/RHICommandListExecutor.h>
#include <ZenRender/RDG/RDGContext.h>
#include <ZenRender/RDG/RenderGraph.h>
#include <initializer_list>

namespace example
{
struct ShaderFile
{
    zen::RHIShaderStage stage;
    const char*         path;
};

zen::UniquePtr<zen::RHICommandListExecutor> CreateExecutor(int argc, char** argv, zen::RHIDeviceDesc desc = {});

zen::RHIResourcePtr<zen::RHIShader> LoadShader(zen::RHICommandListExecutor& executor, std::initializer_list<ShaderFile> files);

bool SubmitAndWait(zen::RHICommandListExecutor& executor,
                   zen::rc::RDGContext&         context,
                   zen::rc::RenderGraph&        graph,
                   zen::RHIViewport*            viewport = nullptr);
} // namespace example
