#include "RenderPlan.h"
#include <algorithm>

namespace zen::rc
{
namespace
{
using detail::FindNamed;
using detail::kUnbound;

template <class T> bool UniqueNames(const HeapVector<T>& values)
{
    bool valid = true;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (values[i].name.IsNone() || FindNamed(values, values[i].name) != i)
        {
            valid = false;
            break;
        }
    }
    return valid;
}

bool Resource(const RenderPort& port)
{
    return port.type == typeid(RDGTexture) || port.type == typeid(RDGBuffer);
}

bool ValidPort(const RenderPort& port)
{
    return port.type != typeid(void) && port.type != typeid(RDGResource)
        && (port.format == DataFormat::eUndefined || port.type == typeid(RDGTexture));
}

bool ValidHostPort(const RenderPort& port)
{
    return ValidPort(port) && !Resource(port);
}

bool ValidOutputPort(const RenderPort& port)
{
    return ValidPort(port) && Resource(port);
}

bool Supports(const HeapVector<NameID>& required, std::span<const NameID> available, std::string& error)
{
    for (NameID name : required)
    {
        if (name.IsNone() || std::find(available.begin(), available.end(), name) == available.end())
        {
            error = fmt::format("Missing renderer capability '{}'", name.CStr());
            break;
        }
    }
    return error.empty();
}

bool SetParameters(detail::FeaturePlan& step, const HeapVector<RenderParameter>& values, std::string& error)
{
    for (size_t i = 0; i < values.size(); ++i)
    {
        const RenderParameter& value = values[i];
        const size_t           index = FindNamed(step.type.defaults, value.name);
        if (FindNamed(values, value.name) != i || index == kUnbound
            || step.type.defaults[index].value.index() != value.value.index())
        {
            error = fmt::format("Invalid or duplicate parameter '{}.{}'", step.name.CStr(), value.name.CStr());
            break;
        }
        step.type.defaults[index].value = value.value;
    }
    return error.empty();
}

// Edges order feature construction only. Physical resource dependencies belong to RDG.
struct Dependencies
{
    size_t             unresolved{0};
    HeapVector<size_t> consumers;
};

struct Connections
{
    const detail::RenderPlan& plan;
    std::string&              error;
    HeapVector<Dependencies>  edges;

    size_t Resolve(const RenderSource& source, const RenderPort* expected, size_t consumer)
    {
        size_t            slot     = kUnbound;
        const RenderPort* port     = nullptr;
        const size_t      producer = FindNamed(plan.steps, source.instance);
        if (source.instance.IsNone())
        {
            slot = FindNamed(plan.inputs, source.port);
            if (slot != kUnbound)
            {
                port = &plan.inputs[slot];
            }
        }
        else if (producer != kUnbound)
        {
            const detail::FeaturePlan& step   = plan.steps[producer];
            const size_t               output = FindNamed(step.type.outputs, source.port);
            if (output != kUnbound)
            {
                slot = step.firstOutput + output;
                port = &step.type.outputs[output];
            }
        }
        if (!port || (expected == nullptr && !Resource(*port)))
        {
            error = fmt::format("Unknown result or source '{}.{}'", source.instance.CStr(), source.port.CStr());
        }
        else if (expected
                 && (expected->type != port->type
                     || (expected->format != DataFormat::eUndefined && port->format != DataFormat::eUndefined
                         && expected->format != port->format)))
        {
            error = fmt::format("Incompatible source '{}.{}' for '{}.{}'", source.instance.CStr(), source.port.CStr(),
                                plan.steps[consumer].name.CStr(), expected->name.CStr());
        }
        else if (producer != kUnbound && consumer != kUnbound)
        {
            edges[producer].consumers.push_back(consumer);
            ++edges[consumer].unresolved;
        }
        return slot;
    }

    bool Bind(size_t                              index,
              const HeapVector<RenderPort>&       ports,
              const HeapVector<RenderConnection>& bindings,
              HeapVector<size_t>&                 slots)
    {
        if (ports.size() != bindings.size() || !UniqueNames(bindings))
        {
            error = fmt::format("Missing or duplicate connections on '{}'", plan.steps[index].name.CStr());
        }
        else
        {
            for (const RenderPort& port : ports)
            {
                const size_t binding = FindNamed(bindings, port.name);
                if (binding == kUnbound)
                {
                    error = fmt::format("Missing connection '{}.{}'", plan.steps[index].name.CStr(), port.name.CStr());
                    break;
                }
                slots.push_back(Resolve(bindings[binding].source, &port, index));
                if (!error.empty())
                {
                    break;
                }
            }
        }
        return error.empty();
    }

    bool Connect(size_t index, const RenderStep& definition, detail::FeaturePlan& step)
    {
        if (!definition.enabledBy.IsNone())
        {
            step.enabledBy = FindNamed(plan.inputs, definition.enabledBy);
            if (step.enabledBy == kUnbound || plan.inputs[step.enabledBy].type != typeid(bool))
            {
                error = fmt::format("Invalid bool gate for '{}'", step.name.CStr());
            }
            else
            {
                Bind(index, step.type.outputs, definition.bypass, step.bypass);
            }
        }
        else if (!definition.bypass.empty())
        {
            error = fmt::format("Bypass without a gate on '{}'", step.name.CStr());
        }
        return error.empty() && Bind(index, step.type.inputs, definition.inputs, step.inputs);
    }

    void Sort(HeapVector<size_t>& order)
    {
        for (size_t i = 0; i < edges.size(); ++i)
        {
            if (edges[i].unresolved == 0)
            {
                order.push_back(i);
            }
        }
        for (size_t i = 0; i < order.size(); ++i)
        {
            for (size_t next : edges[order[i]].consumers)
            {
                if (--edges[next].unresolved == 0)
                {
                    order.push_back(next);
                }
            }
        }
        if (order.size() != edges.size())
        {
            error = "Same-frame feature cycle";
        }
    }
};
} // namespace

bool RenderFeatureRegistry::Register(RenderFeatureType type)
{
    const bool valid = !type.name.IsNone() && type.create && !Find(type.name) && UniqueNames(type.inputs)
                    && UniqueNames(type.outputs) && UniqueNames(type.defaults)
                    && std::all_of(type.inputs.begin(), type.inputs.end(), ValidPort)
                    && std::all_of(type.outputs.begin(), type.outputs.end(), ValidOutputPort);
    if (valid)
    {
        m_types.push_back(std::move(type));
    }
    return valid;
}

const RenderFeatureType* RenderFeatureRegistry::Find(NameID type) const
{
    const size_t index = FindNamed(m_types, type);
    return index == kUnbound ? nullptr : &m_types[index];
}

bool detail::RenderPlan::Compile(const RenderPipeline&        pipeline,
                                 const RenderFeatureRegistry& registry,
                                 std::span<const NameID>      capabilities,
                                 std::string&                 error)
{
    if (pipeline.results.empty() || !UniqueNames(pipeline.steps) || !UniqueNames(pipeline.inputs)
        || !std::all_of(pipeline.inputs.begin(), pipeline.inputs.end(), ValidHostPort))
    {
        error = "Expected named host inputs, unique feature instances and at least one resource result";
    }
    else if (Supports(pipeline.capabilities, capabilities, error))
    {
        inputs    = pipeline.inputs;
        slotCount = inputs.size();
        for (const RenderStep& definition : pipeline.steps)
        {
            const RenderFeatureType* type = registry.Find(definition.type);
            if (!type || type->outputs.size() > kUnbound - slotCount)
            {
                error = fmt::format("Unknown or oversized feature '{}'", definition.type.CStr());
                break;
            }
            FeaturePlan step{definition.name, *type, slotCount};
            if (!Supports(type->capabilities, capabilities, error) || !SetParameters(step, definition.parameters, error))
            {
                break;
            }
            slotCount += type->outputs.size();
            steps.push_back(std::move(step));
        }
    }

    Connections connections{*this, error, HeapVector<Dependencies>(steps.size())};
    for (size_t i = 0; i < steps.size() && error.empty(); ++i)
    {
        connections.Connect(i, pipeline.steps[i], steps[i]);
    }
    if (error.empty())
    {
        connections.Sort(order);
    }
    for (const RenderSource& source : pipeline.results)
    {
        if (!error.empty())
        {
            break;
        }
        const size_t slot = connections.Resolve(source, nullptr, kUnbound);
        if (error.empty() && std::find(results.begin(), results.end(), slot) != results.end())
        {
            error = fmt::format("Repeated result '{}.{}'", source.instance.CStr(), source.port.CStr());
        }
        results.push_back(slot);
    }
    return error.empty();
}
} // namespace zen::rc
