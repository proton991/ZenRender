#pragma once

#include "ZenRender/RDG/RDGContext.h"
#include <typeindex>
#include <variant>

namespace zen::rc
{
class RenderBuild;

enum class RenderEvent : uint8_t
{
    eDiscarded, // Preparation or an abandoned build. No native work.
    eQueued,    // Provisional, followed in submission order by acceptance or rejection.
    eAccepted,
    eRejected
};

class RenderFeature
{
public:
    virtual ~RenderFeature()               = default;
    virtual bool Build(RenderBuild& build) = 0;
    // Only builds that call TrackHistory participate. Acceptance is not GPU completion.
    virtual void OnSubmission(uint64_t frame, RenderEvent event) {}
};

struct RenderPort
{
    NameID          name;
    std::type_index type{typeid(void)};
    DataFormat      format{DataFormat::eUndefined};

    template <class T> static RenderPort Host(NameID name)
    {
        static_assert(!std::is_same_v<std::remove_cvref_t<T>, RDGTexture>
                      && !std::is_same_v<std::remove_cvref_t<T>, RDGBuffer>);
        return {name, typeid(T)};
    }
    static RenderPort Texture(NameID name, DataFormat format = DataFormat::eUndefined)
    {
        return {name, typeid(RDGTexture), format};
    }
    static RenderPort Buffer(NameID name)
    {
        return {name, typeid(RDGBuffer)};
    }
};

struct RenderParameter
{
    NameID                                      name;
    std::variant<bool, uint32_t, float, NameID> value;
};

struct RenderFeatureType
{
    NameID                      name;
    HeapVector<RenderPort>      inputs;
    HeapVector<RenderPort>      outputs;
    HeapVector<RenderParameter> defaults;
    HeapVector<NameID>          capabilities;
    // Called once per instance per live view, with validated setup parameters in defaults order.
    std::function<UniquePtr<RenderFeature>(std::span<const RenderParameter>)> create;
};

class RenderFeatureRegistry
{
public:
    bool                     Register(RenderFeatureType type);
    const RenderFeatureType* Find(NameID type) const;

private:
    HeapVector<RenderFeatureType> m_types;
};

struct RenderSource
{
    NameID instance; // Empty for a host input.
    NameID port;
};

struct RenderConnection
{
    NameID       name;
    RenderSource source;
};

struct RenderStep
{
    NameID                       name;
    NameID                       type;
    HeapVector<RenderConnection> inputs;
    HeapVector<RenderParameter>  parameters;
    NameID                       enabledBy; // A bool host input. When false every output has an explicit alternative.
    HeapVector<RenderConnection> bypass;
};

struct RenderPipeline
{
    HeapVector<RenderPort>   inputs;
    HeapVector<RenderStep>   steps;
    HeapVector<RenderSource> results; // Imported writes. Standalone Render/Prepare require explicit versions.
    HeapVector<NameID>       capabilities;
};
} // namespace zen::rc
