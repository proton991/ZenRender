#include "RenderPlan.h"
#include <bit>
#include <cmath>

namespace zen::rc
{
namespace
{
std::span<const RenderPort> Builtins()
{
    static const RenderPort ports[]{RenderPort::Host<bool>("bool"),
                                    RenderPort::Host<uint32_t>("uint32"),
                                    RenderPort::Host<float>("float"),
                                    RenderPort::Host<NameID>("name"),
                                    RenderPort::Host<RHIResourcePtr<RHITexture>>("image"),
                                    RenderPort::Texture("texture"),
                                    RenderPort::Buffer("buffer")};
    return ports;
}

constexpr uint32_t kMagic    = 0x4746525a; // ZRFG
constexpr uint32_t kVersion  = 2;
constexpr size_t   kMaxBytes = RenderPipeline::kMaxAssetBytes;
constexpr size_t   kMaxItems = 65536;
constexpr size_t   kMaxName  = 4096;

// Share one schema for both directions. Only explicit little-endian scalars and
// length-prefixed strings cross the file boundary, never native object layouts.
template <bool Reading> struct Archive
{
    template <class T> using Field = std::conditional_t<Reading, T, const T>;
    const RenderFeatureRegistry& registry;
    std::string&                 error;
    std::string_view             remaining;
    std::string                  bytes;
    size_t                       items{kMaxItems};
    uint32_t                     version{kVersion};

    bool Check(bool valid, const char* reason)
    {
        if (!valid)
        {
            error = reason;
        }
        return valid;
    }

    template <class T> bool Integer(T& value)
    {
        using Scalar = std::remove_const_t<T>;
        static_assert(std::is_unsigned_v<Scalar>);
        bool valid = false;
        if constexpr (Reading)
        {
            valid = Check(remaining.size() >= sizeof(T), "Truncated graph field");
            if (valid)
            {
                value = 0;
                for (size_t i = 0; i < sizeof(T); ++i)
                {
                    value |= Scalar(static_cast<uint8_t>(remaining[i])) << (8 * i);
                }
                remaining.remove_prefix(sizeof(T));
            }
        }
        else
        {
            valid = Check(sizeof(T) <= kMaxBytes - bytes.size(), "Graph exceeds asset size limit");
            if (valid)
            {
                for (size_t i = 0; i < sizeof(T); ++i)
                {
                    bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
                }
            }
        }
        return valid;
    }

    bool Transfer(Field<NameID>& name)
    {
        uint32_t size  = name.Length();
        bool     valid = Integer(size) && Check(size <= kMaxName, "Graph identifier too long");
        if (valid)
        {
            std::string_view text;
            if constexpr (Reading)
            {
                valid = Check(size <= remaining.size(), "Truncated graph identifier");
                text  = remaining.substr(0, size);
            }
            else
            {
                valid = Check(size <= kMaxBytes - bytes.size(), "Graph exceeds asset size limit");
                text  = name;
            }
            valid = valid && Check(text.find('\0') == std::string_view::npos, "Null byte in graph identifier");
            if (valid)
            {
                if constexpr (Reading)
                {
                    name = NameID(text);
                    remaining.remove_prefix(size);
                }
                else
                {
                    bytes.append(text);
                }
            }
        }
        return valid;
    }

    template <class Sequence> bool List(Sequence& values)
    {
        bool     valid = Check(values.size() <= items, "Too many graph items");
        uint32_t count = valid ? static_cast<uint32_t>(values.size()) : 0;
        valid          = valid && Integer(count) && Check(count <= items, "Too many graph items");
        if (valid)
        {
            items -= count;
            if constexpr (Reading)
            {
                // Every item starts with at least one length or scalar.
                valid = Check(count <= remaining.size() / sizeof(uint32_t), "Truncated graph list");
                if (valid)
                {
                    values.resize(count);
                }
            }
            for (size_t i = 0; valid && i < count; ++i)
            {
                valid = Transfer(values[i]);
            }
        }
        return valid;
    }

    bool Flag(Field<bool>& flag)
    {
        uint32_t   bit   = flag ? 1 : 0;
        const bool valid = Integer(bit) && Check(bit <= 1, "Invalid graph flag");
        if constexpr (Reading)
        {
            flag = bit != 0;
        }
        return valid;
    }

    bool Limit(Field<std::optional<double>>& bound)
    {
        bool       present = bound.has_value();
        uint64_t   bits    = std::bit_cast<uint64_t>(bound.value_or(0));
        const bool valid =
            Flag(present)
            && (!present
                || (Integer(bits) && Check(std::isfinite(std::bit_cast<double>(bits)), "Invalid graph parameter bound")));
        if constexpr (Reading)
        {
            if (valid && present)
            {
                bound = std::bit_cast<double>(bits);
            }
        }
        return valid;
    }

    bool Transfer(Field<RenderParameter>& parameter)
    {
        uint32_t kind  = static_cast<uint32_t>(parameter.value.index());
        bool     valid = Transfer(parameter.name) && Integer(kind) && Check(kind <= 3, "Unknown graph parameter kind");
        if (valid)
        {
            if constexpr (Reading)
            {
                switch (kind)
                {
                    case 0: parameter.value = false; break;
                    case 1: parameter.value = 0u; break;
                    case 2: parameter.value = 0.0f; break;
                    case 3: parameter.value = NameID{}; break;
                }
            }
            if (Field<bool>* value = std::get_if<bool>(&parameter.value))
            {
                valid = Flag(*value);
            }
            else if (Field<uint32_t>* integer = std::get_if<uint32_t>(&parameter.value))
            {
                valid = Integer(*integer);
            }
            else if (Field<float>* real = std::get_if<float>(&parameter.value))
            {
                uint32_t bits = std::bit_cast<uint32_t>(*real);
                valid = Integer(bits) && Check(std::isfinite(std::bit_cast<float>(bits)), "Invalid graph parameter value");
                if constexpr (Reading)
                {
                    *real = std::bit_cast<float>(bits);
                }
            }
            else
            {
                valid = Transfer(*std::get_if<NameID>(&parameter.value));
            }
        }
        return valid && (version == 1 || (Limit(parameter.minimum) && Limit(parameter.maximum) && Transfer(parameter.exposed)));
    }

    bool Transfer(Field<RenderPort>& port)
    {
        NameID   id     = registry.HostName(port.type);
        uint32_t format = static_cast<uint32_t>(port.format);
        bool     valid  = Transfer(port.name) && Transfer(id) && Integer(format);
        if (valid)
        {
            if constexpr (Reading)
            {
                port.type   = registry.HostType(id);
                port.format = static_cast<DataFormat>(format);
            }
            valid = !id.IsNone() && port.type != typeid(void);
            if (!valid)
            {
                error = fmt::format("Unregistered type '{}' for boundary pin '{}'", id.CStr(), port.name.CStr());
            }
        }
        return valid;
    }

    bool Transfer(Field<RenderSource>& source)
    {
        return Transfer(source.instance) && Transfer(source.port);
    }

    bool Transfer(Field<RenderConnection>& connection)
    {
        return Transfer(connection.name) && Transfer(connection.source);
    }

    bool Transfer(Field<RenderStep>& step)
    {
        return Transfer(step.name) && Transfer(step.type) && List(step.inputs) && List(step.parameters)
            && Transfer(step.enabledBy) && List(step.bypass) && (version == 1 || Flag(step.disabled));
    }

    bool Transfer(Field<RenderSubgraph>& group)
    {
        return Transfer(group.name) && List(group.inputs) && List(group.outputs) && List(group.steps) && List(group.results)
            && List(group.defaults);
    }

    bool Transfer(Field<RenderPipeline>& graph)
    {
        uint32_t magic = kMagic;
        // Version 1 stored flat graphs, without group bindings, limits or static bypass.
        // The default member initializers provide those fields during migration.
        return Check(remaining.size() <= kMaxBytes, "Graph exceeds asset size limit") && Integer(magic)
            && Check(magic == kMagic, "Invalid graph signature") && Integer(version)
            && Check(version >= 1 && version <= kVersion, "Unsupported graph schema") && List(graph.inputs) && List(graph.steps)
            && List(graph.results) && List(graph.capabilities) && (version == 1 || List(graph.subgraphs))
            && Check(remaining.empty(), "Unexpected data after graph");
    }
};
} // namespace

bool RenderFeatureRegistry::RegisterHost(RenderPort port)
{
    const bool valid = !port.name.IsNone() && port.type != typeid(void) && port.type != typeid(RDGResource)
                    && HostType(port.name) == typeid(void) && HostName(port.type).IsNone();
    if (valid)
    {
        m_hosts.push_back(port);
    }
    return valid;
}

NameID RenderFeatureRegistry::HostName(std::type_index type) const
{
    NameID id;
    for (const RenderPort& port : Builtins())
    {
        if (port.type == type)
        {
            id = port.name;
            break;
        }
    }
    for (const RenderPort& port : m_hosts)
    {
        if (port.type == type)
        {
            id = port.name;
            break;
        }
    }
    return id;
}

std::type_index RenderFeatureRegistry::HostType(NameID id) const
{
    const size_t    index = detail::FindNamed(m_hosts, id);
    std::type_index type  = index == detail::kUnbound ? typeid(void) : m_hosts[index].type;
    for (const RenderPort& port : Builtins())
    {
        if (port.name == id)
        {
            type = port.type;
            break;
        }
    }
    return type;
}

bool RenderPipeline::Save(std::string& data, std::string& error) const
{
    error.clear();
    Archive<false> writer{registry, error};
    const bool     valid = writer.Transfer(*this);
    if (valid)
    {
        data = std::move(writer.bytes);
    }
    return valid;
}

bool RenderPipeline::Load(std::string_view data, const RenderFeatureRegistry& types, std::string& error)
{
    error.clear();
    Archive<true>  reader{types, error, data};
    RenderPipeline graph;
    const bool     valid = reader.Transfer(graph);
    if (valid)
    {
        graph.registry = types;
        *this          = std::move(graph);
    }
    return valid;
}
} // namespace zen::rc
