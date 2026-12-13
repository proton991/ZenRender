#include "ZenRender/Renderer/ReloadableShader.h"
#include <algorithm>

namespace zen::rc
{
namespace
{
bool SameDescriptor(const RHIShaderResourceDescriptor& a, const RHIShaderResourceDescriptor& b)
{
    return a.name == b.name && a.set == b.set && a.binding == b.binding && a.type == b.type && a.stageFlags == b.stageFlags
        && a.readable == b.readable && a.writable == b.writable && a.bindless == b.bindless && a.arraySize == b.arraySize
        && a.blockSize == b.blockSize;
}

bool SameSet(const RHIShaderResourceDescriptorTable::value_type& a, const RHIShaderResourceDescriptorTable::value_type& b)
{
    return std::ranges::equal(a, b, SameDescriptor);
}

bool SameAttribute(const RHIShaderGroupInfo::VertexInputAttribute& a, const RHIShaderGroupInfo::VertexInputAttribute& b)
{
    return a.location == b.location && a.binding == b.binding && a.offset == b.offset && a.format == b.format;
}

bool SameConstant(const RHIShaderSpecializationConstant& a, const RHIShaderSpecializationConstant& b)
{
    return a.constantId == b.constantId && a.type == b.type && a.stages == b.stages;
}

bool SameModuleSlot(const RHIShaderGroupSPIRV::Module& a, const RHIShaderGroupSPIRV::Module& b)
{
    // Ray-tracing groups select module slots by index, including repeated stages.
    return a.stage == b.stage && !b.code.empty();
}

bool SameInterface(const RHIShader& active, const RHIShader& next)
{
    const RHIShaderCreateInfo previous  = active.GetCreateInfo();
    const RHIShaderCreateInfo candidate = next.GetCreateInfo();
    bool compatible = previous.reflection && candidate.reflection && previous.stageFlags == candidate.stageFlags
                   && std::ranges::equal(active.GetModules().GetModules(), next.GetModules().GetModules(), SameModuleSlot);
    if (compatible)
    {
        const RHIShaderGroupInfo& a = *previous.reflection;
        const RHIShaderGroupInfo& b = *candidate.reflection;
        compatible = a.pushConstants.size == b.pushConstants.size && a.pushConstants.stageFlags == b.pushConstants.stageFlags
                  && a.vertexBindingStride == b.vertexBindingStride
                  && std::ranges::equal(a.vertexInputAttributes, b.vertexInputAttributes, SameAttribute)
                  && std::ranges::equal(a.SRDTable, b.SRDTable, SameSet)
                  && std::ranges::is_permutation(a.specializationConstants, b.specializationConstants, SameConstant);
    }
    return compatible;
}

PipelinePreparationResult Rejected(RHIErrorCode cause, const char* operation)
{
    return {PipelinePreparationStatus::eFailed, MakeRHIError(cause, operation, __FILE__, __LINE__)};
}
} // namespace

ReloadableShader::ReloadableShader(RDGContext& context, RHIShader* initial, Prepare prepare) :
    m_context(context), m_prepare(std::move(prepare))
{
    if (initial && m_context.OwnsResource(*initial) && !initial->GetStageFlags().IsEmpty()
        && initial->GetCreateInfo().reflection.has_value())
    {
        m_active = RHIResourcePtr<RHIShader>(initial);
    }
}

ReloadableShader::~ReloadableShader()
{
    Cancel(m_generation);
}

uint64_t ReloadableShader::BeginReload()
{
    uint64_t generation = 0;
    if (m_active && !m_preparing && m_generation < UINT64_MAX && !m_context.AreSubmissionsBlocked())
    {
        Cancel(m_generation);
        generation = ++m_generation;
        m_pending  = true;
    }
    return generation;
}

bool ReloadableShader::Cancel(uint64_t generation)
{
    const bool cancelled = m_pending && generation == m_generation && !m_preparing;
    if (cancelled)
    {
        m_pending = false;
        if (m_candidate)
        {
            m_context.InvalidateShaderPipelines(*m_candidate);
            m_candidate.Reset();
        }
    }
    return cancelled;
}

PipelinePreparationResult ReloadableShader::TryPublish(uint64_t generation, RHIShader* replacement)
{
    PipelinePreparationResult result;
    if (!m_pending || generation != m_generation || m_preparing)
    {
        result = Rejected(RHIErrorCode::eCancelled, "Stale or recursive shader reload");
    }
    else if (!replacement || replacement == m_active.Get() || !m_context.OwnsResource(*replacement)
             || (m_candidate && replacement != m_candidate.Get()))
    {
        result = Rejected(RHIErrorCode::eInvalidArgument, "Invalid shader reload candidate");
        Cancel(generation);
    }
    else if (!m_candidate && !SameInterface(*m_active, *replacement))
    {
        result = Rejected(RHIErrorCode::eUnsupported, "Incompatible shader interface");
        Cancel(generation);
    }
    else
    {
        if (!m_candidate)
        {
            m_candidate = RHIResourcePtr<RHIShader>(replacement);
        }
        m_preparing = true;
        if (m_context.AreSubmissionsBlocked())
        {
            result = Rejected(RHIErrorCode::eCancelled, "Shader reload on blocked context");
        }
        else
        {
            result =
                m_prepare ? m_prepare(m_context, replacement) : PipelinePreparationResult{PipelinePreparationStatus::eReady};
        }
        m_preparing = false;

        if (result.error.IsFailure() || result.status == PipelinePreparationStatus::eFailed
            || m_context.AreSubmissionsBlocked())
        {
            result.status = PipelinePreparationStatus::eFailed;
            result.error =
                RHIErrorOr(result.error, MakeRHIError(RHIErrorCode::eBackendFailure, "Shader preparation", __FILE__, __LINE__));
            Cancel(generation);
        }
        else if (result.status == PipelinePreparationStatus::eReady)
        {
            // Recorded graphs and in-flight batches retain their original resources independently.
            m_context.InvalidateShaderPipelines(*m_active);
            m_active  = std::move(m_candidate);
            m_pending = false;
        }
    }
    return result;
}
} // namespace zen::rc
