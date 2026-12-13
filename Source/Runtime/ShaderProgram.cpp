#include "ZenRender/Runtime/ShaderProgram.h"
#include "ZenRender/Runtime/RenderDevice.h"
#include "ZenRHI/RHIShaderUtil.h"
#include "ZenFoundation/Memory/Memory.h"
#include "ZenFoundation/Utils/Errors.h"
#include "ZenFoundation/Utils/ThreadPool.h"
#include <algorithm>
#include <fstream>
#include <limits>

namespace zen::rc
{
namespace
{
// RHIShaderGroupSPIRV takes ownership of std::vector<uint8_t>. Read directly into it.
bool LoadModule(const std::filesystem::path& path, RHIShaderStage stage, RHIShaderGroupSPIRV& modules)
{
    std::ifstream        file(path, std::ios::binary | std::ios::ate);
    const std::streamoff size   = file.tellg();
    bool                 loaded = false;
    if (!file.is_open())
    {
        ZEN_LOG_ERROR("Cannot open shader module '{}'", path.string());
    }
    else if (size <= 0 || size % sizeof(uint32_t) != 0 || size > std::numeric_limits<std::streamsize>::max()
             || static_cast<uintmax_t>(size) > std::numeric_limits<size_t>::max())
    {
        ZEN_LOG_ERROR("Invalid SPIR-V size for '{}' ({} bytes)", path.string(), size);
    }
    else
    {
        std::vector<uint8_t> code(static_cast<size_t>(size));
        file.seekg(0);
        if (file.read(reinterpret_cast<char*>(code.data()), static_cast<std::streamsize>(size)))
        {
            modules.AppendOwnedStageSPIRV(stage, std::move(code));
            loaded = true;
        }
        else
        {
            ZEN_LOG_ERROR("Cannot read shader module '{}'", path.string());
        }
    }
    return loaded;
}

RHIShaderCreateInfo ReflectModules(RHIShaderCreateInfo info, uint32_t maxSets)
{
    if (info.spirv)
    {
        RHIShaderGroupInfo reflection;
        if (RHIShaderUtil::ReflectShaderGroupInfo(info.spirv, maxSets, reflection))
        {
            info.reflection = std::move(reflection);
        }
        else
        {
            info.spirv.Reset();
        }
    }
    return info;
}
} // namespace

struct ShaderProgramManager::ReflectionBatch
{
    struct Pending
    {
        ShaderProgram*                   program{nullptr};
        std::future<RHIShaderCreateInfo> modules;
        bool                             warmup{false};
    };

    ThreadPool<void, uint32_t> workers{16u};
    HashMap<NameID, Pending>   pending;
};

ShaderProgram::ShaderProgram(RenderDevice* device, NameID name) : m_device(device), m_name(name)
{
    ZEN_VERIFY_MSG(device != nullptr, "Shader programs require a live render device");
}

ShaderProgram::~ShaderProgram()
{
    if (m_pShader != nullptr)
    {
        m_device->DeferReleaseResource(m_pShader);
    }
}

void ShaderProgram::AddShaderStage(RHIShaderStage stage, const std::string& path)
{
    ZEN_VERIFY_MSG(stage < RHIShaderStage::eMax, "Invalid shader stage");
    // RT groups address an ordered list and can have multiple modules for the same stage.
    m_stages.push_back({stage, path});
}

void ShaderProgram::InitBuiltIn(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    ShaderProgramManager::ReflectionBatch* batch = m_device->GetShaderProgramManager().m_batch;
    if (batch != nullptr)
    {
        batch->pending[m_name].modules =
            batch->workers.Push(&ReflectModules, ReadShaderModules(constants), m_device->GetGPUInfo().maxBoundDescriptorSets);
    }
    else
    {
        Init(constants);
    }
}

bool ShaderProgram::Init(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants)
{
    return CreateFromModules(ReadShaderModules(constants));
}

RHIShaderCreateInfo ShaderProgram::ReadShaderModules(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants) const
{
    const ShaderProgramManager& manager = m_device->GetShaderProgramManager();
    RHIShaderCreateInfo         info{};
    info.name = m_name;
    info.specializationConstants.assign(constants.begin(), constants.end());
    info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
    for (const StageFile& source : m_stages)
    {
        std::string path = source.path;
        if (manager.m_selectVariant)
        {
            manager.m_selectVariant(path, m_allowInvocationReorder);
        }
        if (!LoadModule(manager.m_directory / path, source.stage, *info.spirv))
        {
            info.spirv.Reset();
            break;
        }
        info.stageFlags.SetFlag(RHIShaderStageToFlagBits(source.stage));
        if (m_device->GetRHI().GetDeviceDesc().PipelineStatistics())
        {
            ZEN_LOG_INFO("Shader module: shader='{}' source='{}'", m_name.CStr(), path);
        }
        info.spirvFileName[ToUnderlying(source.stage)] = std::move(path);
    }
    return info;
}

bool ShaderProgram::CreateFromModules(const RHIShaderCreateInfo& info)
{
    RHIShader* shader = info.spirv ? m_device->GetRHI().CreateShader(info) : nullptr;
    if (shader == nullptr)
    {
        ZEN_LOG_ERROR("Shader '{}' initialization failed", m_name.CStr());
    }
    else
    {
        RHIShader* previous = m_pShader;
        m_pShader           = shader;
        if (previous != nullptr)
        {
            m_device->DeferReleaseResource(previous);
        }
    }
    return shader != nullptr;
}

ShaderProgram* ShaderProgramManager::CreateShaderProgram(NameID name)
{
    ShaderProgram* program = ZEN_NEW() ShaderProgram(&m_device, name);
    StoreProgram(program);
    return program;
}

void ShaderProgramManager::StoreProgram(ShaderProgram* program)
{
    ZEN_VERIFY_MSG(program != nullptr && program->m_device == &m_device, "Shader program belongs to another device");
    ShaderProgram*& slot = m_batch ? m_batch->pending[program->GetName()].program : m_programCache[program->GetName()];
    if (slot != program)
    {
        ShaderProgram* previous = slot;
        slot                    = program;
        if (previous != nullptr)
        {
            ZEN_DELETE(previous);
        }
    }
}

void ShaderProgramManager::StoreWarmedComputeProgram(ShaderProgram* program)
{
    StoreProgram(program);
    const NameID name = program->GetName();
    if (m_batch != nullptr)
    {
        m_batch->pending[name].warmup = true;
    }
    else if (std::ranges::find(m_initializationWarmups, name) == m_initializationWarmups.end())
    {
        m_initializationWarmups.push_back(name);
    }
}

bool ShaderProgramManager::BuildPrograms(void (*registerPrograms)(RenderDevice*))
{
    ZEN_VERIFY_MSG(m_batch == nullptr && registerPrograms != nullptr, "Invalid or nested shader registration");
    ReflectionBatch batch;
    m_batch = &batch;
    registerPrograms(&m_device);
    m_batch    = nullptr;

    bool valid = true;
    for (HashMap<NameID, ReflectionBatch::Pending>::value_type& entry : batch.pending)
    {
        ReflectionBatch::Pending& job = entry.second;
        if (job.program != nullptr && job.modules.valid())
        {
            valid = job.program->CreateFromModules(job.modules.get()) && valid;
        }
        else if (job.program == nullptr || job.program->GetShader() == nullptr)
        {
            ZEN_LOG_ERROR("Missing program or shader for '{}'", entry.first.CStr());
            valid = false;
        }
    }
    for (HashMap<NameID, ReflectionBatch::Pending>::value_type& entry : batch.pending)
    {
        ReflectionBatch::Pending& job = entry.second;
        if (!valid)
        {
            if (job.program != nullptr)
            {
                ZEN_DELETE(job.program);
            }
        }
        else if (job.warmup)
        {
            StoreWarmedComputeProgram(job.program);
        }
        else
        {
            StoreProgram(job.program);
        }
    }
    return valid;
}

void ShaderProgramManager::Destroy()
{
    ZEN_VERIFY_MSG(m_batch == nullptr, "Cannot destroy shader programs during registration");
    for (HashMap<NameID, ShaderProgram*>::value_type& entry : m_programCache)
    {
        ZEN_DELETE(entry.second);
    }
    m_programCache.clear();
    m_initializationWarmups.clear();
}
} // namespace zen::rc
