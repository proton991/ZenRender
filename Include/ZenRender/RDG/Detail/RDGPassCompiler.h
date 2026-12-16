#pragma once
#include "ZenRender/RDG/RDGPass.h"
#include "ZenRHI/RHIShaderParameters.h"

namespace zen::rc
{
class RDGContext;
enum class RDGCompiledPassType : uint8_t
{
    eNone       = 0,
    eGraphics   = 1,
    eCompute    = 2,
    eTransfer   = 3,
    eRayTracing = 4,
    eMax        = 5
};

struct RDGCompiledPass
{
    RDGCompiledPass() = default;

    RDGCompiledPass(RDGCompiledPassType t) : type(t) {}

    RDGCompiledPassType type{RDGCompiledPassType::eNone};
    NameID              passTag;
    RDGQueuePreference  queuePreference{RDGQueuePreference::eDefault};
};

struct RDGShaderPass : RDGCompiledPass
{
    RDGShaderPass(RDGCompiledPassType type) : RDGCompiledPass(type) {}

    RHIPipeline*               pPipeline{nullptr};
    RHIBatchedShaderParameters shaderParameters{};
    struct IndirectBinding
    {
        RDGBuffer  resource;
        RHIBuffer* buffer;
    };
    HeapVector<IndirectBinding> indirectBindings;

    size_t GetDynamicStorageBytes() const
    {
        return shaderParameters.GetStorageBytes() + indirectBindings.capacity() * sizeof(IndirectBinding);
    }
};

struct RDGGraphicsPass : RDGShaderPass
{
    RHIRenderingLayout*      pRenderingLayout{nullptr};
    RDGGeometryBuffer        geometryBuffer;
    HeapVector<RHIPipeline*> pipelineVariants;

    RDGGraphicsPass() : RDGShaderPass(RDGCompiledPassType::eGraphics) {}

    size_t GetStorageBytes() const
    {
        return sizeof(*this) + GetDynamicStorageBytes() + geometryBuffer.vertexBuffers.capacity() * sizeof(RHIBuffer*)
             + pipelineVariants.capacity() * sizeof(RHIPipeline*);
    }
};

struct RDGDispatchPass : RDGShaderPass
{
    RDGDispatchPass() : RDGShaderPass(RDGCompiledPassType::eCompute) {}

    size_t GetStorageBytes() const
    {
        return sizeof(*this) + GetDynamicStorageBytes();
    }
};

struct RDGTransferPass : RDGCompiledPass
{
    RDGTransferQueueCapabilities queueCapabilities;

    RDGTransferPass() : RDGCompiledPass(RDGCompiledPassType::eTransfer) {}
};

// Create RDGPass
// Create RDGResources && declare resource accesses in RDG
class PipelineBatch;
class RDGPassCompiler
{
public:
    explicit RDGPassCompiler(RDGContext* context, RenderGraph* pRDG) : m_context(context), m_pRDG(pRDG) {}

    static void      Collect(PipelineBatch& batch, const RDGGraphicsPassDesc& desc);
    static void      Collect(PipelineBatch& batch, const RDGDispatchPassDesc& desc);
    RDGGraphicsPass* CompileGraphicsPass(const RDGGraphicsPassDesc& desc);

    RDGDispatchPass* CompileDispatchPass(const RDGDispatchPassDesc& desc);

private:
    // Without a graph, every check logs its message and fails.
    bool Check(bool condition, RDGErrorCode code, std::string_view message);

    // Formats only when that message is reported: a failed condition or a missing graph.
    template <typename... Args>
    bool CheckFormat(bool condition, RDGErrorCode code, fmt::format_string<Args...> format, Args&&... args)
    {
        const bool reported = !condition || m_pRDG == nullptr;

        return Check(condition, code, reported ? fmt::format(format, std::forward<Args>(args)...) : std::string());
    }

    bool BuildIndirectBindings(const RDGPassDescBase& desc, RDGShaderPass& pass);

    struct ShaderParameterBuilder;

    bool BuildShaderParameters(RHIShader* shader, const RDGPassDescBase* pDesc, RHIBatchedShaderParameters& parameters);

    RDGContext*  m_context{nullptr};
    RenderGraph* m_pRDG{nullptr};
};
} // namespace zen::rc
