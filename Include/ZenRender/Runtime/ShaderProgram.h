#pragma once
#include "ZenRHI/RHIResource.h"
#include "ZenFoundation/Templates/HashMap.h"
#include "ZenFoundation/Templates/HeapVector.h"
#include "ZenFoundation/Templates/NameID.h"
#include <filesystem>
#include <functional>

namespace zen::rc
{
class RenderDevice;

// A program borrows its device. Release it before device teardown or transfer ownership
// to the device's manager. Graphs retain the shader selected at pass declaration.
class ShaderProgram
{
public:
    struct StageFile
    {
        RHIShaderStage stage;
        std::string    path;
    };

    ShaderProgram(RenderDevice* device, NameID name);
    virtual ~ShaderProgram();
    ShaderProgram(const ShaderProgram&)            = delete;
    ShaderProgram& operator=(const ShaderProgram&) = delete;

    NameID GetName() const
    {
        return m_name;
    }

    RHIShader* GetShader() const
    {
        return m_pShader;
    }

    // Reinitialization replaces the RHI shader only after creation succeeds.
    bool Init(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {});

protected:
    void AddShaderStage(RHIShaderStage stage, const std::string& path);
    void InitBuiltIn(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {});

    bool m_allowInvocationReorder{true};

private:
    friend class ShaderProgramManager;
    RHIShaderCreateInfo ReadShaderModules(const HashMap<uint32_t, RHIShaderSpecializationValue>& constants) const;
    bool                CreateFromModules(const RHIShaderCreateInfo& info);

    RenderDevice*         m_device;
    NameID                m_name;
    HeapVector<StageFile> m_stages;
    RHIShader*            m_pShader{nullptr};
};

class ComputeFileSP : public ShaderProgram
{
public:
    ComputeFileSP(RenderDevice*                                          device,
                  NameID                                                 name,
                  const std::string&                                     path,
                  const HashMap<uint32_t, RHIShaderSpecializationValue>& specializationConstants = {}) :
        ShaderProgram(device, name)
    {
        AddShaderStage(RHIShaderStage::eCompute, path);
        InitBuiltIn(specializationConstants);
    }
};

class RayTracingFileSP : public ShaderProgram
{
public:
    RayTracingFileSP(RenderDevice*                                          device,
                     NameID                                                 name,
                     const HeapVector<StageFile>&                           modules,
                     bool                                                   allowInvocationReorder = true,
                     const HashMap<uint32_t, RHIShaderSpecializationValue>& constants              = {}) :
        ShaderProgram(device, name)
    {
        m_allowInvocationReorder = allowInvocationReorder;
        for (const StageFile& module : modules)
        {
            AddShaderStage(module.stage, module.path);
        }
        InitBuiltIn(constants);
    }
};

class HybridGraphicsSP : public ShaderProgram
{
public:
    HybridGraphicsSP(RenderDevice*                                          device,
                     NameID                                                 name,
                     const char*                                            vertex,
                     const char*                                            fragment,
                     const HashMap<uint32_t, RHIShaderSpecializationValue>& specializationConstants = {}) :
        ShaderProgram(device, name)
    {
        AddShaderStage(RHIShaderStage::eVertex, vertex);
        AddShaderStage(RHIShaderStage::eFragment, fragment);
        InitBuiltIn(specializationConstants);
    }
};

// All registration, lookup and destruction happen on the render owner. Reflection
// workers only receive owned module data. The owner creates and publishes RHI shaders.
class ShaderProgramManager
{
public:
    ShaderProgramManager(const ShaderProgramManager&)            = delete;
    ShaderProgramManager& operator=(const ShaderProgramManager&) = delete;

    // Optional policy for selecting a compiled variant before resolving the module path.
    using VariantSelector = std::function<void(std::string& path, bool allowInvocationReorder)>;
    void SetVariantSelector(VariantSelector selectVariant)
    {
        m_selectVariant = std::move(selectVariant);
    }

    const VariantSelector& GetVariantSelector() const
    {
        return m_selectVariant;
    }

    ShaderProgram* CreateShaderProgram(NameID name);

    // Register file programs in one batch. No staged program is published on failure.
    bool BuildPrograms(void (*registerPrograms)(RenderDevice*));

    // Takes ownership of a program allocated with ZEN_NEW for this device.
    void StoreProgram(ShaderProgram* program);
    void StoreWarmedComputeProgram(ShaderProgram* program);
    void Destroy();

    ShaderProgram* RequestShaderProgram(NameID name) const
    {
        const auto it = m_programCache.find(name);
        return it != m_programCache.end() ? it->second : nullptr;
    }

    const HashMap<NameID, ShaderProgram*>& GetPrograms() const
    {
        return m_programCache;
    }

    const HeapVector<NameID>& GetInitializationWarmups() const
    {
        return m_initializationWarmups;
    }

private:
    friend class RenderDevice;
    friend class ShaderProgram;
    struct ReflectionBatch;

    ShaderProgramManager(RenderDevice& device, std::filesystem::path directory) :
        m_device(device), m_directory(std::move(directory))
    {}

    RenderDevice&                   m_device;
    std::filesystem::path           m_directory;
    VariantSelector                 m_selectVariant;
    ReflectionBatch*                m_batch{nullptr};
    HashMap<NameID, ShaderProgram*> m_programCache;
    HeapVector<NameID>              m_initializationWarmups;
};
} // namespace zen::rc
