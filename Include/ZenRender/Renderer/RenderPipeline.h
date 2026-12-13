#pragma once

#include "ZenRender/RDG/RDGContext.h"
#include <optional>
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

    bool Accepts(const RenderPort& source) const;
};

struct RenderParameter
{
    NameID                                      name;
    std::variant<bool, uint32_t, float, NameID> value;
    std::optional<double>                       minimum; // Inclusive limits on numeric defaults.
    std::optional<double>                       maximum;
    NameID                                      exposed; // On a nested step, read this parameter from its enclosing subgraph.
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
    // Opt in only when an unused instance has no required side effects (including history writes).
    bool allowCulling{false};
    // Opt into reuse across compatible configurations. Change the key when factory captures,
    // borrowed services or output semantics change. An empty key always creates a fresh instance.
    NameID historyKey;
};

class RenderFeatureRegistry
{
public:
    bool                               Register(RenderFeatureType type);
    const RenderFeatureType*           Find(NameID type) const;
    std::span<const RenderFeatureType> Types() const
    {
        return {m_types.data(), m_types.size()};
    }

    // Map application-defined host types to stable IDs for persisted boundary pins.
    template <class T> bool RegisterHost(NameID id)
    {
        return RegisterHost(RenderPort::Host<T>(id));
    }
    NameID          HostName(std::type_index type) const;
    std::type_index HostType(NameID id) const;

private:
    friend struct RenderPipeline;
    struct Native
    {
        std::type_index type;
        NameID          name;
    };
    NameID                        Resolve(std::type_index type, RenderFeatureType (*declare)());
    bool                          RegisterHost(RenderPort port);
    HeapVector<RenderFeatureType> m_types;
    HeapVector<RenderPort>        m_hosts;
    HeapVector<Native>            m_native;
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
    bool                         disabled{false}; // Always use the bypass.
};

// Instances reference a definition by type name. Internal host sources name boundary inputs.
struct RenderSubgraph
{
    NameID                       name;
    HeapVector<RenderPort>       inputs;
    HeapVector<RenderPort>       outputs;
    HeapVector<RenderStep>       steps;
    HeapVector<RenderConnection> results;
    HeapVector<RenderParameter>  defaults;
};

struct RenderDiagnostic
{
    NameID      instance;
    NameID      port;
    std::string message;
};

struct RenderPipeline
{
    HeapVector<RenderPort>     inputs;
    HeapVector<RenderStep>     steps;
    HeapVector<RenderSource>   results; // Imported writes. Standalone Render/Prepare require explicit versions.
    HeapVector<NameID>         capabilities;
    RenderFeatureRegistry      registry;
    HeapVector<RenderSubgraph> subgraphs;

    template <class T> RenderSource AddInput(NameID name)
    {
        inputs.push_back(RenderPort::Host<T>(name));
        return {{}, name};
    }

    template <class T> bool AddFeature(NameID                       name,
                                       HeapVector<RenderConnection> connections = {},
                                       HeapVector<RenderParameter>  parameters  = {},
                                       NameID                       enabledBy   = {},
                                       HeapVector<RenderConnection> bypass      = {})
    {
        const NameID id = registry.Resolve(typeid(T), &T::Type);
        if (!id.IsNone())
        {
            steps.push_back({name, id, std::move(connections), std::move(parameters), enabledBy, std::move(bypass)});
        }
        return !id.IsNone();
    }

    // Called only after successful validation, once per retained native step. Requested
    // identifies the final producer, feedsResult includes its transitive input dependencies.
    using Visit =
        std::function<void(NameID instance, const RenderFeatureType& type, bool conditional, bool requested, bool feedsResult)>;
    bool Validate(RenderDiagnostic& diagnostic, std::span<const NameID> available = {}, const Visit& visit = {}) const;
    // Binary assets may contain incomplete drafts. Validate or Configure before execution.
    static constexpr size_t kMaxAssetBytes = 8 * 1024 * 1024;
    bool                    Save(std::string& data, std::string& error) const;
    bool                    Load(std::string_view data, const RenderFeatureRegistry& types, std::string& error);
};
} // namespace zen::rc
