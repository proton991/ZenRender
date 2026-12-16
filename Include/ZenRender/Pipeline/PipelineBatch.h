#pragma once
#include "PipelineWarmup.h"
#include "ZenRHI/RHIResource.h"
#include <memory>

namespace zen::rc
{
class RDGContext;

struct PipelineProgress
{
    size_t      required{};
    size_t      requiredReady{};
    size_t      total{};
    size_t      ready{};
    size_t      failed{};
    size_t      pending{};
    size_t      stock{};
    size_t      stockReady{};
    std::string slowest;
    std::string error;
    bool        RequiredReady() const
    {
        return requiredReady == required;
    }
};

// A render-owner list of immutable descriptions. No graph resources or native
// pipeline handles are borrowed. Reset before replacing the view or its shaders.
class PipelineBatch
{
public:
    PipelineBatch();
    ~PipelineBatch();
    void                  Add(RHIShader& shader, bool required = true);
    void                  Add(const RHIGfxPipelineCreateInfo&                        info,
                              const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {},
                              bool                                                   required  = true);
    void                  Add(const RHIRayTracingPipelineCreateInfo& info);
    void                  MarkStock();
    using Rank = uint32_t (*)(std::string_view);
    void                  Prioritize(Rank rank);
#if defined(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    PipelineProgress Poll(RDGContext& context, size_t backgroundLimit, size_t admissionLimit);
    size_t           Cancel(RDGContext& context);
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace zen::rc
