#include "RenderPlan.h"
#include <algorithm>
#include <cmath>

namespace zen::rc
{
namespace
{
using detail::FeaturePlan;
using detail::FindNamed;
using detail::kUnbound;
using detail::RenderPlan;

// Bound both definition checks and the total contracts expanded by nested instances.
constexpr size_t kMaxNodes    = 4096;
constexpr size_t kMaxDepth    = 32;
constexpr size_t kMaxSlots    = 65536;
constexpr size_t kMaxContract = 4096;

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
        && (port.format == DataFormat::eUndefined
            || (port.type == typeid(RDGTexture) && GetTextureFormatBlockInfo(port.format).bytes != 0));
}

bool InRange(const RenderParameter& parameter)
{
    double value   = 0;
    bool   numeric = true;
    if (const float* real = std::get_if<float>(&parameter.value))
    {
        value = *real;
    }
    else if (const uint32_t* integer = std::get_if<uint32_t>(&parameter.value))
    {
        value = *integer;
    }
    else
    {
        numeric = false;
    }
    return std::isfinite(value)
        && (!parameter.minimum || (numeric && std::isfinite(*parameter.minimum) && value >= *parameter.minimum))
        && (!parameter.maximum || (numeric && std::isfinite(*parameter.maximum) && value <= *parameter.maximum));
}

bool ValidContract(const HeapVector<RenderPort>&      inputs,
                   const HeapVector<RenderPort>&      outputs,
                   const HeapVector<RenderParameter>& defaults)
{
    return inputs.size() <= kMaxContract && outputs.size() <= kMaxContract && defaults.size() <= kMaxContract
        && UniqueNames(inputs) && UniqueNames(outputs) && UniqueNames(defaults)
        && std::all_of(inputs.begin(), inputs.end(), ValidPort) && std::all_of(outputs.begin(), outputs.end(), ValidPort)
        && std::all_of(defaults.begin(), defaults.end(),
                       [](const RenderParameter& value) { return value.exposed.IsNone() && InRange(value); });
}

struct Compiler
{
    const RenderPipeline&        pipeline;
    const RenderFeatureRegistry& registry;
    std::span<const NameID>      available;
    RenderDiagnostic&            error;
    RenderPlan&                  plan;
    size_t                       expanded{0};
    size_t                       bindingsLeft{kMaxSlots};

    void Fail(NameID instance, NameID port, std::string message)
    {
        error = {instance, port, std::move(message)};
    }

    bool Supports(NameID instance, const HeapVector<NameID>& required)
    {
        for (NameID name : required)
        {
            if (name.IsNone() || std::find(available.begin(), available.end(), name) == available.end())
            {
                Fail(instance, {}, fmt::format("Missing capability '{}' for '{}'", name.CStr(), instance.CStr()));
                break;
            }
        }
        return error.message.empty();
    }

    bool SetParameters(FeaturePlan&                       step,
                       const HeapVector<RenderParameter>& values,
                       const HeapVector<RenderParameter>& enclosing)
    {
        for (size_t i = 0; i < values.size(); ++i)
        {
            const RenderParameter& value       = values[i];
            const size_t           index       = FindNamed(step.type.defaults, value.name);
            const RenderParameter* replacement = &value;
            if (!value.exposed.IsNone())
            {
                const size_t source = FindNamed(enclosing, value.exposed);
                replacement         = source == kUnbound ? nullptr : &enclosing[source];
            }
            if (FindNamed(values, value.name) != i || index == kUnbound || !replacement
                || step.type.defaults[index].value.index() != replacement->value.index())
            {
                Fail(step.name, value.name,
                     fmt::format("Invalid or duplicate parameter '{}.{}'", step.name.CStr(), value.name.CStr()));
                break;
            }
            RenderParameter& resolved = step.type.defaults[index];
            resolved.value            = replacement->value;
            if (!InRange(resolved))
            {
                Fail(step.name, value.name, fmt::format("Parameter '{}.{}' out of range", step.name.CStr(), value.name.CStr()));
                break;
            }
        }
        return error.message.empty();
    }

    // Check the definition graph too, so unused recursive groups cannot enter a library.
    bool CheckDefinition(size_t index, HeapVector<uint8_t>& state, size_t depth)
    {
        const RenderSubgraph& group = pipeline.subgraphs[index];
        if (state[index] == 1 || depth > kMaxDepth)
        {
            Fail(group.name, {}, fmt::format("Recursive or too deeply nested subgraph '{}'", group.name.CStr()));
        }
        else if (state[index] == 0)
        {
            state[index] = 1;
            for (const RenderStep& step : group.steps)
            {
                const size_t nested = FindNamed(pipeline.subgraphs, step.type);
                if (nested != kUnbound && !CheckDefinition(nested, state, depth + 1))
                {
                    break;
                }
            }
            state[index] = 2;
        }
        return error.message.empty();
    }

    bool CheckPipeline()
    {
        if (pipeline.results.empty() || pipeline.inputs.size() > kMaxContract || pipeline.results.size() > kMaxContract
            || pipeline.subgraphs.size() > kMaxNodes)
        {
            Fail({}, {}, "Expected a bounded pipeline with at least one resource result");
        }
        for (size_t i = 0; i < pipeline.inputs.size() && error.message.empty(); ++i)
        {
            const RenderPort& port = pipeline.inputs[i];
            if (port.name.IsNone() || FindNamed(pipeline.inputs, port.name) != i || !ValidPort(port) || Resource(port))
            {
                Fail({}, port.name, fmt::format("Invalid or duplicate host input '{}'", port.name.CStr()));
            }
        }
        if (error.message.empty() && Supports({}, pipeline.capabilities))
        {
            HeapVector<uint8_t> state(pipeline.subgraphs.size(), 0);
            for (size_t i = 0; i < pipeline.subgraphs.size() && error.message.empty(); ++i)
            {
                const RenderSubgraph& group = pipeline.subgraphs[i];
                if (group.name.IsNone() || registry.Find(group.name) || FindNamed(pipeline.subgraphs, group.name) != i
                    || !ValidContract(group.inputs, group.outputs, group.defaults))
                {
                    Fail(group.name, {}, fmt::format("Invalid or duplicate subgraph contract '{}'", group.name.CStr()));
                }
                else
                {
                    CheckDefinition(i, state, 1);
                }
            }
        }
        return error.message.empty();
    }
};

// Each scope resolves local names. All scopes use the same frame slots and native instance list.
struct Dependencies
{
    struct Edge
    {
        size_t step;
        NameID port;
    };
    size_t           unresolved{0};
    HeapVector<Edge> consumers;
};

struct Scope
{
    Compiler&                     compiler;
    const HeapVector<RenderStep>& definitions;
    const FeaturePlan*            parent;
    size_t                        depth;
    HeapVector<FeaturePlan>       steps;
    HeapVector<Dependencies>      edges;
    HeapVector<size_t>            order;

    bool Define()
    {
        if (depth > kMaxDepth || definitions.size() > kMaxNodes - compiler.expanded)
        {
            compiler.Fail(parent ? parent->name : NameID{}, {}, "Subgraph expansion limit exceeded");
        }
        else
        {
            compiler.expanded += definitions.size();
            edges.resize(definitions.size());
            steps.reserve(definitions.size());
        }
        for (size_t i = 0; i < definitions.size() && compiler.error.message.empty(); ++i)
        {
            const RenderStep& definition = definitions[i];
            const NameID      local      = definition.name;
            if (local.IsNone() || FindNamed(definitions, local) != i
                || std::string_view(local).find('\0') != std::string_view::npos
                || std::string_view(local).find('/') != std::string_view::npos
                || (parent && parent->name.Length() + local.Length() + 1 > 4096))
            {
                compiler.Fail(local, {}, fmt::format("Invalid or duplicate feature instance '{}'", local.CStr()));
                break;
            }
            const NameID name = parent ? NameID(fmt::format("{}/{}", parent->name.CStr(), local.CStr())) : local;
            FeaturePlan  step{name, {}, compiler.plan.slotCount};
            const size_t group = FindNamed(compiler.pipeline.subgraphs, definition.type);
            if (group != kUnbound)
            {
                const RenderSubgraph& nested = compiler.pipeline.subgraphs[group];
                step.type                    = {nested.name, nested.inputs, nested.outputs, nested.defaults};
            }
            else if (const RenderFeatureType* type = compiler.registry.Find(definition.type))
            {
                step.type = *type;
            }
            else
            {
                compiler.Fail(name, {}, fmt::format("Unknown feature '{}' at '{}'", definition.type.CStr(), name.CStr()));
                break;
            }
            const size_t bindings = step.type.inputs.size() + step.type.defaults.size();
            if (step.type.outputs.size() > kMaxSlots - compiler.plan.slotCount || bindings > compiler.bindingsLeft)
            {
                compiler.Fail(name, {}, fmt::format("Expanded binding limit exceeded at '{}'", name.CStr()));
                break;
            }
            const HeapVector<RenderParameter> empty;
            if (compiler.Supports(name, step.type.capabilities)
                && compiler.SetParameters(step, definition.parameters, parent ? parent->type.defaults : empty))
            {
                step.disabled            = definition.disabled;
                step.conditional         = step.disabled || !definition.enabledBy.IsNone() || (parent && parent->conditional);
                compiler.plan.slotCount += step.type.outputs.size();
                compiler.bindingsLeft   -= bindings;
                steps.push_back(std::move(step));
            }
        }
        return compiler.error.message.empty();
    }

    const HeapVector<RenderPort>& Inputs() const
    {
        return parent ? parent->type.inputs : compiler.pipeline.inputs;
    }

    size_t InputSlot(size_t index) const
    {
        return parent ? parent->inputs[index] : index;
    }

    size_t Resolve(const RenderSource& source, const RenderPort* expected, size_t consumer)
    {
        size_t            slot     = kUnbound;
        const RenderPort* port     = nullptr;
        const size_t      producer = FindNamed(definitions, source.instance);
        if (source.instance.IsNone())
        {
            const size_t index = FindNamed(Inputs(), source.port);
            if (index != kUnbound)
            {
                port = &Inputs()[index];
                slot = InputSlot(index);
            }
        }
        else if (producer != kUnbound)
        {
            const FeaturePlan& step   = steps[producer];
            const size_t       output = FindNamed(step.type.outputs, source.port);
            if (output != kUnbound)
            {
                slot = step.firstOutput + output;
                port = &step.type.outputs[output];
            }
        }
        if (!expected && (!port || !Resource(*port)))
        {
            compiler.Fail(source.instance, source.port,
                          fmt::format("Unknown or non-resource result '{}.{}'", source.instance.CStr(), source.port.CStr()));
        }
        else if (expected && (!port || !expected->Accepts(*port)))
        {
            const NameID destination = consumer == kUnbound ? parent->name : steps[consumer].name;
            compiler.Fail(destination, expected->name,
                          fmt::format("{} source '{}.{}' for '{}.{}'", port ? "Incompatible" : "Unknown",
                                      source.instance.CStr(), source.port.CStr(), destination.CStr(), expected->name.CStr()));
        }
        else if (producer != kUnbound && consumer != kUnbound)
        {
            edges[producer].consumers.push_back({consumer, expected->name});
            ++edges[consumer].unresolved;
        }
        return slot;
    }

    bool Bind(size_t                              index,
              const HeapVector<RenderPort>&       ports,
              const HeapVector<RenderConnection>& bindings,
              HeapVector<size_t>&                 slots)
    {
        const NameID instance = index == kUnbound ? parent->name : steps[index].name;
        for (size_t i = 0; i < bindings.size(); ++i)
        {
            const NameID pin = bindings[i].name;
            if (FindNamed(ports, pin) == kUnbound || FindNamed(bindings, pin) != i)
            {
                compiler.Fail(instance, pin,
                              fmt::format("Unknown or duplicate connection '{}.{}'", instance.CStr(), pin.CStr()));
                break;
            }
        }
        for (const RenderPort& port : ports)
        {
            if (!compiler.error.message.empty())
            {
                break;
            }
            const size_t binding = FindNamed(bindings, port.name);
            if (binding == kUnbound)
            {
                compiler.Fail(instance, port.name,
                              fmt::format("Missing connection '{}.{}'", instance.CStr(), port.name.CStr()));
                break;
            }
            slots.push_back(Resolve(bindings[binding].source, &port, index));
        }
        return compiler.error.message.empty();
    }

    bool Connect(size_t index)
    {
        const RenderStep& definition = definitions[index];
        FeaturePlan&      step       = steps[index];
        if (!definition.enabledBy.IsNone())
        {
            const size_t gate = FindNamed(Inputs(), definition.enabledBy);
            if (gate == kUnbound || Inputs()[gate].type != typeid(bool))
            {
                compiler.Fail(step.name, definition.enabledBy,
                              fmt::format("Invalid bool gate '{}.{}'", step.name.CStr(), definition.enabledBy.CStr()));
            }
            else
            {
                step.enabledBy = InputSlot(gate);
            }
        }
        if (compiler.error.message.empty())
        {
            if (step.disabled || step.enabledBy != kUnbound)
            {
                Bind(index, step.type.outputs, definition.bypass, step.bypass);
            }
            else if (!definition.bypass.empty())
            {
                compiler.Fail(step.name, definition.bypass.front().name,
                              fmt::format("Bypass without a gate on '{}'", step.name.CStr()));
            }
        }
        return compiler.error.message.empty() && Bind(index, step.type.inputs, definition.inputs, step.inputs);
    }

    bool Sort()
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
            for (const Dependencies::Edge& next : edges[order[i]].consumers)
            {
                if (--edges[next.step].unresolved == 0)
                {
                    order.push_back(next.step);
                }
            }
        }
        if (order.size() != edges.size())
        {
            // Select an unresolved predecessor for each blocked node, then walk back
            // past downstream consumers to report a pin on the cycle itself.
            HeapVector<Dependencies::Edge> previous(edges.size());
            size_t                         index = 0;
            for (size_t i = 0; i < edges.size(); ++i)
            {
                if (edges[i].unresolved)
                {
                    index = i;
                    for (const Dependencies::Edge& next : edges[i].consumers)
                    {
                        previous[next.step] = {i, next.port};
                    }
                }
            }
            for (size_t i = 0; i < edges.size(); ++i)
            {
                index = previous[index].step;
            }
            const NameID name = steps[index].name;
            const NameID pin  = previous[index].port;
            compiler.Fail(name, pin, fmt::format("Same-frame feature cycle at '{}.{}'", name.CStr(), pin.CStr()));
        }
        return compiler.error.message.empty();
    }

    void Emit(HeapVector<size_t>& execution)
    {
        // Validate the entire graph before pruning. Emit children before their parent
        // so a group can forward selected results from the same set of frame slots.
        for (size_t index : order)
        {
            FeaturePlan& step = steps[index];
            if (!step.type.create)
            {
                const RenderSubgraph& group =
                    compiler.pipeline.subgraphs[FindNamed(compiler.pipeline.subgraphs, step.type.name)];
                Scope nested{compiler, group.steps, &step, depth + 1};
                if (!nested.Compile(step.children, step.results, &group))
                {
                    break;
                }
            }
            execution.push_back(compiler.plan.steps.size());
            compiler.plan.steps.push_back(std::move(step));
        }
    }

    bool Compile(HeapVector<size_t>& execution, HeapVector<size_t>& results, const RenderSubgraph* group = nullptr)
    {
        if (Define())
        {
            for (size_t i = 0; i < steps.size(); ++i)
            {
                if (!Connect(i))
                {
                    break;
                }
            }
        }
        if (compiler.error.message.empty() && Sort())
        {
            if (group)
            {
                Bind(kUnbound, group->outputs, group->results, results);
            }
            else
            {
                for (const RenderSource& source : compiler.pipeline.results)
                {
                    const size_t slot = Resolve(source, nullptr, kUnbound);
                    if (!compiler.error.message.empty())
                    {
                        break;
                    }
                    if (std::find(results.begin(), results.end(), slot) != results.end())
                    {
                        compiler.Fail(source.instance, source.port,
                                      fmt::format("Repeated result '{}.{}'", source.instance.CStr(), source.port.CStr()));
                        break;
                    }
                    results.push_back(slot);
                }
            }
        }
        if (compiler.error.message.empty())
        {
            Emit(execution);
        }
        return compiler.error.message.empty();
    }
};

// Demand crosses a group only through the boundary slots its parent reads.
// Internal effects and their dependencies remain live even in a detached group.
struct Liveness
{
    enum Usage : uint8_t
    {
        Unused,
        SideEffect,
        Dependency,
        Result
    };

    RenderPlan&                  plan;
    const RenderPipeline::Visit& visit;
    HeapVector<Usage>            usage = HeapVector<Usage>(plan.slotCount, Unused);
    HeapVector<size_t>           slots = HeapVector<size_t>(plan.slotCount, kUnbound);
    size_t                       retained{0};

    void Require(size_t slot, Usage demand)
    {
        usage[slot] = std::max(usage[slot], demand);
    }

    void Trace(HeapVector<size_t>& order)
    {
        for (size_t i = order.size(); i > 0; --i)
        {
            size_t&      index  = order[i - 1];
            FeaturePlan& step   = plan.steps[index];
            const bool   native = bool(step.type.create);
            if (step.disabled)
            {
                // Both routes have been validated. A static bypass can never enter the
                // primary branch, even if the branch contains nested history writers.
                step.enabledBy = kUnbound;
                step.inputs.clear();
                step.children.clear();
            }
            Usage needed = native && !step.type.allowCulling ? SideEffect : Unused;
            for (size_t output = 0; output < step.type.outputs.size(); ++output)
            {
                const Usage demand = usage[step.firstOutput + output];
                needed             = std::max(needed, demand);
                if (!native && !step.disabled)
                {
                    Require(step.results[output], demand);
                }
                if (!step.bypass.empty())
                {
                    Require(step.bypass[output], demand);
                }
            }
            if (!native)
            {
                Trace(step.children);
            }
            if (needed == Unused && step.children.empty())
            {
                index = kUnbound;
                continue;
            }

            const bool  feedsResult = needed >= Dependency && !step.disabled;
            const Usage upstream    = feedsResult ? Dependency : SideEffect;
            if (step.enabledBy != kUnbound)
            {
                Require(step.enabledBy, upstream);
            }
            if (native)
            {
                for (size_t input : step.inputs)
                {
                    Require(input, upstream);
                }
                // A native feature publishes and validates its full contract, including
                // every bypass value. Only synthetic boundaries can shed unused pins.
                for (size_t bypass : step.bypass)
                {
                    Require(bypass, SideEffect);
                }
                if (visit)
                {
                    visit(step.name, step.type, step.conditional, feedsResult && needed == Result, feedsResult);
                }
            }
        }
        if (!order.empty())
        {
            order.erase(std::remove(order.begin(), order.end(), kUnbound), order.end());
        }
    }

    void PackBindings(FeaturePlan& step)
    {
        const bool group = !step.type.create;
        size_t     count = 0;
        for (size_t i = 0; i < step.inputs.size(); ++i)
        {
            const size_t source = step.inputs[i];
            if (!group || usage[source] != Unused)
            {
                step.inputs[count]        = slots[source];
                step.type.inputs[count++] = step.type.inputs[i];
            }
        }
        step.inputs.resize(count);
        step.type.inputs.resize(count);
        if (step.enabledBy != kUnbound)
        {
            step.enabledBy = slots[step.enabledBy];
        }

        const size_t first = plan.slotCount;
        count              = 0;
        for (size_t i = 0; i < step.type.outputs.size(); ++i)
        {
            const size_t output = step.firstOutput + i;
            if (!group || usage[output] != Unused)
            {
                slots[output] = plan.slotCount++;
                if (group)
                {
                    step.results[count] = slots[step.disabled ? step.bypass[i] : step.results[i]];
                }
                if (!step.bypass.empty())
                {
                    step.bypass[count] = slots[step.bypass[i]];
                }
                step.type.outputs[count++] = step.type.outputs[i];
            }
        }
        step.firstOutput = first;
        step.type.outputs.resize(count);
        if (group)
        {
            step.results.resize(count);
        }
        if (!step.bypass.empty())
        {
            step.bypass.resize(count);
        }
    }

    // Revisit the original emission order, moving retained steps and slots down
    // in place. Frame execution and history matching see only dense bindings.
    void Pack(HeapVector<size_t>& order)
    {
        for (size_t& index : order)
        {
            FeaturePlan& step = plan.steps[index];
            Pack(step.children);
            PackBindings(step);
            if (retained != index)
            {
                plan.steps[retained] = std::move(step);
            }
            index = retained++;
        }
    }

    void Apply()
    {
        for (size_t slot : plan.results)
        {
            Require(slot, Result);
        }
        Trace(plan.order);
        plan.slotCount = plan.inputs.size();
        for (size_t i = 0; i < plan.slotCount; ++i)
        {
            slots[i] = i;
        }
        Pack(plan.order);
        plan.steps.resize(retained);
        for (size_t& slot : plan.results)
        {
            slot = slots[slot];
        }
    }
};
} // namespace

bool RenderPort::Accepts(const RenderPort& source) const
{
    return type == source.type
        && (format == DataFormat::eUndefined || source.format == DataFormat::eUndefined || format == source.format);
}

bool RenderFeatureRegistry::Register(RenderFeatureType type)
{
    const bool valid =
        !type.name.IsNone() && type.create && !Find(type.name) && ValidContract(type.inputs, type.outputs, type.defaults);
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

NameID RenderFeatureRegistry::Resolve(std::type_index type, RenderFeatureType (*declare)())
{
    NameID id;
    for (const Native& native : m_native)
    {
        if (type == native.type)
        {
            id = native.name;
            break;
        }
    }
    if (id.IsNone() && Register(declare()))
    {
        id = m_types.back().name;
        m_native.push_back({type, id});
    }
    return id;
}

bool detail::RenderPlan::Compile(const RenderPipeline&        pipeline,
                                 const RenderFeatureRegistry& registry,
                                 std::span<const NameID>      capabilities,
                                 RenderDiagnostic&            diagnostic,
                                 const RenderPipeline::Visit& visit)
{
    diagnostic = {};
    Compiler compiler{pipeline, registry, capabilities, diagnostic, *this};
    if (compiler.CheckPipeline())
    {
        inputs    = pipeline.inputs;
        slotCount = inputs.size();
        Scope root{compiler, pipeline.steps, nullptr, 0};
        if (root.Compile(order, results))
        {
            Liveness{*this, visit}.Apply();
        }
    }
    return diagnostic.message.empty();
}

bool RenderPipeline::Validate(RenderDiagnostic& diagnostic, std::span<const NameID> available, const Visit& visit) const
{
    RenderPlan plan;
    return plan.Compile(*this, registry, available, diagnostic, visit);
}
} // namespace zen::rc
