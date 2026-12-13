#include "ZenRender/Renderer/Renderer.h"
#include "RenderPlan.h"

namespace zen::rc
{
namespace
{
using detail::FeaturePlan;
using detail::FindNamed;
using detail::kUnbound;
using Slot = std::variant<std::monostate, RenderInput, RDGTexture, RDGBuffer>;

bool IsWrittenTarget(RenderGraph& graph, RDGResource resource, bool allowAutomatic = false)
{
    RDGResourceInfo info;
    return graph.GetResourceManager()->GetResourceInfo(resource, info) && info.lifeCycle == RDGResourceLifeCycle::eImported
        && (info.version > 0 || (allowAutomatic && !resource.IsVersioned()));
}

RDGResource Resource(const Slot& slot)
{
    RDGResource resource;
    if (const RDGTexture* texture = std::get_if<RDGTexture>(&slot))
    {
        resource = *texture;
    }
    else if (const RDGBuffer* buffer = std::get_if<RDGBuffer>(&slot))
    {
        resource = *buffer;
    }
    return resource;
}

bool Matches(RenderGraph& graph, const RenderPort& port, const Slot& slot)
{
    bool valid = false;
    if (const RDGTexture* texture = std::get_if<RDGTexture>(&slot))
    {
        RDGTextureDesc desc;
        valid = port.type == typeid(RDGTexture) && graph.GetResourceManager()->GetTextureDesc(*texture, desc)
             && (port.format == DataFormat::eUndefined || port.format == desc.texFormat.format);
    }
    else if (const RDGBuffer* buffer = std::get_if<RDGBuffer>(&slot))
    {
        valid = port.type == typeid(RDGBuffer) && graph.GetResourceManager()->IsValid(*buffer);
    }
    else if (const RenderInput* host = std::get_if<RenderInput>(&slot))
    {
        valid = port.type == host->Port().type;
    }
    return valid;
}

struct LiveView
{
    uint64_t                             id;
    HeapVector<UniquePtr<RenderFeature>> features;
};

bool SamePort(const RenderPort& a, const RenderPort& b)
{
    return a.name == b.name && a.type == b.type && a.format == b.format;
}

bool SameParameter(const RenderParameter& a, const RenderParameter& b)
{
    return a.name == b.name && a.value == b.value;
}

bool SameBindings(const HeapVector<size_t>& previous, const HeapVector<size_t>& next, const HeapVector<size_t>& origins)
{
    return std::ranges::equal(previous, next,
                              [&origins](size_t oldSlot, size_t newSlot) { return oldSlot == origins[newSlot]; });
}

// Translate candidate slots to their previous producers in build order. A removed,
// rewired or unkeyed producer invalidates every downstream history that depends on it.
HeapVector<size_t> ReusableInstances(const detail::RenderPlan& previous, const detail::RenderPlan& next)
{
    HeapVector<size_t> reuse(next.steps.size(), kUnbound);
    HeapVector<size_t> origins(next.slotCount, kUnbound);
    for (size_t i = 0; i < next.inputs.size(); ++i)
    {
        const size_t prior = FindNamed(previous.inputs, next.inputs[i].name);
        if (prior != kUnbound && SamePort(previous.inputs[prior], next.inputs[i]))
        {
            origins[i] = prior;
        }
    }
    for (size_t i = 0; i < next.steps.size(); ++i)
    {
        const FeaturePlan& step  = next.steps[i];
        const size_t       prior = FindNamed(previous.steps, step.name);
        if (prior != kUnbound)
        {
            const FeaturePlan& old = previous.steps[prior];
            // A nested gate can also be controlled by an enclosing group. Reset those
            // histories conservatively rather than inferring an equivalent gate expression.
            const bool gate = step.enabledBy == kUnbound
                                ? old.enabledBy == kUnbound
                                : old.enabledBy != kUnbound && origins[step.enabledBy] == old.enabledBy;
            const bool stable =
                gate && !step.disabled && !old.disabled && step.conditional == old.conditional
                && (!step.conditional || std::string_view(step.name).find('/') == std::string_view::npos)
                && bool(step.type.create) == bool(old.type.create)
                && (!step.type.create || (!step.type.historyKey.IsNone() && step.type.historyKey == old.type.historyKey))
                && step.type.name == old.type.name && std::ranges::equal(step.type.inputs, old.type.inputs, SamePort)
                && std::ranges::equal(step.type.outputs, old.type.outputs, SamePort)
                && std::ranges::equal(step.type.defaults, old.type.defaults, SameParameter)
                && SameBindings(old.inputs, step.inputs, origins) && SameBindings(old.bypass, step.bypass, origins)
                && SameBindings(old.results, step.results, origins);
            if (stable)
            {
                reuse[i] = prior;
                for (size_t output = 0; output < step.type.outputs.size(); ++output)
                {
                    origins[step.firstOutput + output] = old.firstOutput + output;
                }
            }
        }
    }
    return reuse;
}

struct HistoryUpdates
{
    uint64_t                       view;
    uint64_t                       frame;
    SmallVector<RenderFeature*, 4> features;
    RHISubmissionTicket            ticket;
    bool                           blocked{false};

    void Notify(RenderEvent event) const
    {
        for (RenderFeature* feature : features)
        {
            feature->OnSubmission(frame, event);
        }
    }
};
} // namespace

struct RenderBuild::Access
{
    RenderGraph&             graph;
    const FeaturePlan&       step;
    HeapVector<Slot>&        slots;
    HistoryUpdates&          updates;
    HeapVector<RDGResource>* historyWrites;
    RDGResult&               result;

    bool Write(NameID name, const Slot& value)
    {
        const size_t index = FindNamed(step.type.outputs, name);
        const bool   valid = result && graph.GetResult() && index != kUnbound
                          && std::holds_alternative<std::monostate>(slots[step.firstOutput + index])
                          && Matches(graph, step.type.outputs[index], value);
        if (valid)
        {
            slots[step.firstOutput + index] = value;
        }
        else if (graph.GetResult())
        {
            result.CheckFormat(false, RDGErrorCode::eBinding, "Invalid or duplicate output '{}.{}'", step.name.CStr(),
                               name.CStr());
        }
        return valid;
    }
};

RenderGraph& RenderBuild::Graph() const
{
    return m_access.graph;
}

NameID RenderBuild::Instance() const
{
    return m_access.step.name;
}

uint64_t RenderBuild::View() const
{
    return m_access.updates.view;
}

uint64_t RenderBuild::Frame() const
{
    return m_access.updates.frame;
}

const void* RenderBuild::Read(NameID name, std::type_index type) const
{
    const FeaturePlan& step  = m_access.step;
    const size_t       index = FindNamed(step.type.inputs, name);
    const void*        value = nullptr;
    if (index != kUnbound && step.type.inputs[index].type == type)
    {
        const Slot& slot = m_access.slots[step.inputs[index]];
        if (const RenderInput* host = std::get_if<RenderInput>(&slot))
        {
            value = host->Value();
        }
        else if (type == typeid(RDGTexture))
        {
            value = std::get_if<RDGTexture>(&slot);
        }
        else if (type == typeid(RDGBuffer))
        {
            value = std::get_if<RDGBuffer>(&slot);
        }
    }
    if (!value)
    {
        m_access.result.CheckFormat(false, RDGErrorCode::eBinding, "Invalid input '{}.{}'", step.name.CStr(), name.CStr());
    }
    return value;
}

RDGTexture RenderBuild::Texture(NameID name) const
{
    const RDGTexture* value = Input<RDGTexture>(name);
    return value ? *value : RDGTexture{};
}

RDGBuffer RenderBuild::Buffer(NameID name) const
{
    const RDGBuffer* value = Input<RDGBuffer>(name);
    return value ? *value : RDGBuffer{};
}

bool RenderBuild::Output(NameID name, RDGTexture value)
{
    return m_access.Write(name, value);
}

bool RenderBuild::Output(NameID name, RDGBuffer value)
{
    return m_access.Write(name, value);
}

bool RenderBuild::WriteHost(const RenderInput& input)
{
    return m_access.Write(input.Port().name, input);
}

bool RenderBuild::TrackHistory(RDGResource written)
{
    const bool valid = Graph().GetResult()
                    && m_access.result.Check(m_access.historyWrites != nullptr, RDGErrorCode::eLifecycle,
                                             "TrackHistory requires renderer-owned submission")
                    && IsWrittenTarget(Graph(), written);
    if (valid)
    {
        m_access.historyWrites->push_back(written);
    }
    else if (Graph().GetResult())
    {
        m_access.result.CheckFormat(false, RDGErrorCode::eVersion, "Feature '{}' history needs a versioned imported write",
                                    Instance().CStr());
    }
    return valid;
}

struct Renderer::State
{
    explicit State(RDGContext& device) : context(device) {}

    RDGContext&                context;
    detail::RenderPlan         plan;
    HeapVector<LiveView>       views;
    HeapVector<HistoryUpdates> pending;
    HeapVector<Slot>           slots;
    HeapVector<RDGResource>    historyWrites;
    UniquePtr<RenderGraph>     standalone;
    RDGResult                  result;
    RenderDiagnostic           diagnostic;
    uint64_t                   frame{0};
    bool                       active{false};
    bool                       rejected{false};

    // A feature callback must not invalidate the current view or reopen the graph.
    struct Operation
    {
        explicit Operation(State& state) : owner(state.active ? nullptr : &state)
        {
            if (owner)
            {
                owner->active     = true;
                owner->result     = {};
                owner->diagnostic = {};
            }
        }

        ~Operation()
        {
            if (owner)
            {
                owner->active = false;
            }
        }

        explicit operator bool() const
        {
            return owner != nullptr;
        }

        State* owner;
    };

    LiveView* FindView(uint64_t id)
    {
        LiveView* found = nullptr;
        for (LiveView& view : views)
        {
            if (view.id == id)
            {
                found = &view;
                break;
            }
        }
        return found;
    }

    bool Instantiate(const detail::RenderPlan& candidate, LiveView& view, std::span<const size_t> reuse = {})
    {
        view.features.reserve(candidate.steps.size());
        for (const FeaturePlan& step : candidate.steps)
        {
            UniquePtr<RenderFeature> feature;
            if (!step.disabled && step.type.create && (reuse.empty() || reuse[view.features.size()] == kUnbound))
            {
                feature = step.type.create(step.type.defaults);
                if (!result.CheckFormat(bool(feature), RDGErrorCode::eCallback, "Failed to instantiate '{}'", step.name.CStr()))
                {
                    diagnostic = {step.name, {}, result.message};
                    break;
                }
            }
            view.features.push_back(std::move(feature));
        }
        return bool(result);
    }

    bool Resolve(bool wait)
    {
        // Only deliver callbacks for tickets observed ready before Poll published extractions
        // and committed the corresponding resource history on the render owner.
        size_t ready = 0;
        while (ready < pending.size() && (wait || pending[ready].ticket.IsReady()))
        {
            ++ready;
        }
        const bool healthy = context.Poll(wait);
        for (size_t i = 0; i < ready; ++i)
        {
            HistoryUpdates& update = pending[i];
            // A late failure invalidates all dependent provisional frames on this ordered context.
            rejected |= update.blocked || update.ticket.Wait().submission != RHISubmissionResult::eSuccess;
            update.Notify(rejected ? RenderEvent::eRejected : RenderEvent::eAccepted);
        }
        if (ready != 0)
        {
            pending.erase(pending.begin(), pending.begin() + ready);
        }
        return healthy;
    }

    bool Bind(std::span<const RenderInput> inputs)
    {
        if (result.Check(inputs.size() == plan.inputs.size(), RDGErrorCode::eBinding, "Expected one value per host input"))
        {
            for (const RenderInput& input : inputs)
            {
                const RenderPort& port  = input.Port();
                const size_t      index = FindNamed(plan.inputs, port.name);
                if (index == kUnbound || plan.inputs[index].type != port.type
                    || !std::holds_alternative<std::monostate>(slots[index]))
                {
                    result.CheckFormat(false, RDGErrorCode::eBinding, "Unknown, duplicate or mistyped host input '{}'",
                                       port.name.CStr());
                    break;
                }
                slots[index] = input;
            }
        }
        return bool(result);
    }

    bool BuildStep(RenderBuild::Access& access, LiveView& view, RenderFeature* feature)
    {
        RenderGraph&       graph   = access.graph;
        const FeaturePlan& step    = access.step;
        const RenderInput* gate    = step.enabledBy != kUnbound ? std::get_if<RenderInput>(&slots[step.enabledBy]) : nullptr;
        const bool         enabled = !step.disabled && (!gate || *static_cast<const bool*>(gate->Value()));
        if (enabled)
        {
            for (size_t i = 0; i < step.inputs.size(); ++i)
            {
                const RenderPort& port = step.type.inputs[i];
                if (port.format != DataFormat::eUndefined && !Matches(graph, port, slots[step.inputs[i]]))
                {
                    result.CheckFormat(false, RDGErrorCode::eBinding, "Unexpected texture format for '{}.{}'", step.name.CStr(),
                                       port.name.CStr());
                    break;
                }
            }
            if (result && !feature)
            {
                RecordSteps(step.children, graph, view, access.updates, access.historyWrites);
            }
            else if (result)
            {
                RenderBuild    build(access);
                const size_t   firstWrite = historyWrites.size();
                const size_t   firstPass  = graph.m_nodes.size();
                const uint64_t generation = graph.m_buildGeneration;
                const bool     built      = feature->Build(build);
                if (historyWrites.size() != firstWrite)
                {
                    access.updates.features.push_back(feature);
                }
                if (!graph.GetResult())
                {
                    result.Fail(graph.GetResult().code, graph.GetResult().message);
                }
                else if (result.Check(graph.m_buildGeneration == generation
                                          && graph.GetExecutionState() == RDGExecutionState::eBuilding,
                                      RDGErrorCode::eLifecycle, "A feature changed its graph's recording lifetime"))
                {
                    graph.LabelPasses(firstPass, step.name, view.id);
                }
                if (!built)
                {
                    result.CheckFormat(false, RDGErrorCode::eCallback, "Feature '{}' failed to build", step.name.CStr());
                }
            }
        }

        for (size_t i = 0; i < step.type.outputs.size() && result; ++i)
        {
            Slot&             output  = slots[step.firstOutput + i];
            const RenderPort& port    = step.type.outputs[i];
            const bool        forward = !enabled || !feature;
            if (forward)
            {
                output = slots[enabled ? step.results[i] : step.bypass[i]];
            }
            const bool valid = forward ? Matches(graph, port, output) : !std::holds_alternative<std::monostate>(output);
            if (!valid)
            {
                result.CheckFormat(false, RDGErrorCode::eBinding, "Missing or invalid output '{}.{}'", step.name.CStr(),
                                   port.name.CStr());
            }
        }
        return bool(result);
    }

    void RecordSteps(const HeapVector<size_t>& order,
                     RenderGraph&              graph,
                     LiveView&                 view,
                     HistoryUpdates&           updates,
                     HeapVector<RDGResource>*  writes)
    {
        for (size_t step : order)
        {
            RenderBuild::Access access{graph, plan.steps[step], slots, updates, writes, result};
            if (!BuildStep(access, view, view.features[step].Get()))
            {
                if (diagnostic.message.empty())
                {
                    diagnostic = {access.step.name, {}, result.message};
                }
                break;
            }
        }
    }

    // A later builder may advance the same allocation. Check only after all branches have run,
    // before any result or history update can be handed off to the executor.
    void ValidatePersistentWrites(RenderGraph& graph, size_t firstPass, bool embedded)
    {
        RDGResourceManager& resources = *graph.GetResourceManager();
        for (RDGResource written : historyWrites)
        {
            if (!result.Check(resources.IsFinalVersion(written), RDGErrorCode::eVersion,
                              "A history write must select the final imported version"))
            {
                break;
            }
        }
        if (result)
        {
            for (size_t index : plan.results)
            {
                const RDGResource written = Resource(slots[index]);
                const bool        valid   = IsWrittenTarget(graph, written, embedded)
                                         && (!written.IsVersioned() || resources.IsFinalVersion(written))
                                         && (!embedded || graph.HasDeclaredWrite(written, firstPass));
                if (!result.Check(valid, RDGErrorCode::eVersion, "A required result must select the final imported write"))
                {
                    break;
                }
            }
        }
    }

    bool Record(RenderGraph& graph, std::span<const RenderInput> inputs, HistoryUpdates& updates, bool embedded)
    {
        LiveView* view = FindView(updates.view);
        // Hosts own their frame poll. Only poll a second time if this renderer still has standalone handoffs.
        const bool poll = !embedded || !pending.empty();
        if (result.CheckFormat(view != nullptr, RDGErrorCode::eLifecycle, "Unknown view {}", updates.view)
            && result.Check(poll ? Resolve(false) : !context.AreSubmissionsBlocked(), RDGErrorCode::eSubmission,
                            "RDG submissions are blocked")
            && Bind(inputs))
        {
            const size_t firstPass = graph.m_nodes.size();
            RecordSteps(plan.order, graph, *view, updates, embedded ? nullptr : &historyWrites);
            if (result)
            {
                ValidatePersistentWrites(graph, firstPass, embedded);
            }
        }
        return bool(result);
    }

    bool BuildStandalone(std::span<const RenderInput> inputs, HistoryUpdates& updates)
    {
        if (!standalone)
        {
            standalone = MakeUnique<RenderGraph>(context, "Renderer");
        }
        return standalone->Begin() && Record(*standalone, inputs, updates, false) && standalone->End();
    }

    void ClearBindings()
    {
        // Release borrowed host values and logical handles before returning to the caller.
        for (Slot& slot : slots)
        {
            slot = std::monostate{};
        }
        historyWrites.clear();
    }

    void Finish(HistoryUpdates& updates, const RDGSubmission& submission)
    {
        if (!standalone->GetResult())
        {
            result.Fail(standalone->GetResult().code, standalone->GetResult().message);
        }
        ClearBindings();
        standalone->Reset();

        if (!updates.features.empty())
        {
            if (submission.IsQueued())
            {
                // A blocked context can still own a handed-off batch. Hold the view through its ticket.
                updates.blocked = !submission.IsSubmitted();
                updates.ticket  = submission.Ticket();
                updates.Notify(RenderEvent::eQueued);
                pending.push_back(std::move(updates));
            }
            else
            {
                // A synchronous submission can follow an earlier handoff on the same executor.
                if (!pending.empty())
                {
                    Resolve(false);
                }
                const RenderEvent event = submission.IsSubmitted() ? RenderEvent::eAccepted : RenderEvent::eRejected;
                updates.Notify(submission.GetStatus() == RDGSubmissionStatus::eInvalid ? RenderEvent::eDiscarded : event);
            }
        }
    }
};

Renderer::Renderer(RDGContext& context) : m_state(MakeUnique<State>(context)) {}

Renderer::~Renderer()
{
    m_state->active = true;
    if (!m_state->pending.empty())
    {
        m_state->Resolve(true);
    }
}

bool Renderer::Configure(const RenderPipeline& pipeline, std::span<const NameID> capabilities)
{
    return Configure(pipeline, pipeline.registry, capabilities);
}

bool Renderer::Configure(const RenderPipeline&        pipeline,
                         const RenderFeatureRegistry& registry,
                         std::span<const NameID>      capabilities)
{
    State& state      = *m_state;
    bool   configured = false;
    if (State::Operation operation{state})
    {
        detail::RenderPlan plan;
        if (!plan.Compile(pipeline, registry, capabilities, state.diagnostic))
        {
            state.result.Fail(RDGErrorCode::eBinding, state.diagnostic.message);
        }
        else if (state.result.Check(state.pending.empty() && state.context.IsValid(), RDGErrorCode::eLifecycle,
                                    "Configure requires a valid context with no unconfirmed history"))
        {
            HeapVector<LiveView>     replacement;
            const HeapVector<size_t> reuse = state.views.empty() ? HeapVector<size_t>{} : ReusableInstances(state.plan, plan);
            replacement.reserve(state.views.size());
            for (const LiveView& view : state.views)
            {
                replacement.push_back(LiveView{view.id});
                if (!state.Instantiate(plan, replacement.back(), {reuse.data(), reuse.size()}))
                {
                    break;
                }
            }
            if (state.result)
            {
                // All fallible work is complete. No old feature was moved while a
                // later factory could still reject the replacement.
                for (size_t i = 0; i < replacement.size(); ++i)
                {
                    for (size_t step = 0; step < reuse.size(); ++step)
                    {
                        if (reuse[step] != kUnbound)
                        {
                            replacement[i].features[step] = std::move(state.views[i].features[reuse[step]]);
                        }
                    }
                }
                state.views = std::move(replacement);
                state.plan  = std::move(plan);
                state.slots.resize(state.plan.slotCount);
                configured = true;
            }
        }
        if (!configured && state.diagnostic.message.empty())
        {
            state.diagnostic.message = state.result.message;
        }
    }
    return configured;
}

bool Renderer::AddView(uint64_t view)
{
    State& state = *m_state;
    bool   added = false;
    if (State::Operation operation{state})
    {
        if (state.result.CheckFormat(!state.plan.steps.empty() && !state.FindView(view), RDGErrorCode::eLifecycle,
                                     "Unconfigured renderer or duplicate view {}", view))
        {
            LiveView candidate{view};
            if (state.Instantiate(state.plan, candidate))
            {
                state.views.push_back(std::move(candidate));
                added = true;
            }
        }
    }
    return added;
}

bool Renderer::HasView(uint64_t view) const
{
    return m_state->FindView(view) != nullptr;
}

bool Renderer::RemoveView(uint64_t view)
{
    State& state   = *m_state;
    bool   removed = false;
    if (State::Operation operation{state})
    {
        state.Resolve(false);
        LiveView*  found   = state.FindView(view);
        const bool pending = std::any_of(state.pending.begin(), state.pending.end(),
                                         [view](const HistoryUpdates& update) { return update.view == view; });
        if (state.result.CheckFormat(found && !pending, RDGErrorCode::eLifecycle,
                                     "Unknown view or unconfirmed history for view {}", view))
        {
            state.views.erase(found);
            removed = true;
        }
    }
    return removed;
}

bool Renderer::Build(RenderGraph& graph, uint64_t view, std::span<const RenderInput> inputs)
{
    State&     state = *m_state;
    bool       built = false;
    const bool open  = graph.GetExecutionState() == RDGExecutionState::eBuilding;
    if (State::Operation operation{state})
    {
        if (!graph.GetResult())
        {
            state.result.Fail(graph.GetResult().code, graph.GetResult().message);
        }
        else if (state.result.Check(open && graph.BelongsTo(state.context), RDGErrorCode::eLifecycle,
                                    "Build requires an open graph from the renderer's context"))
        {
            HistoryUpdates updates{view, ++state.frame};
            built = state.Record(graph, inputs, updates, true);
            state.ClearBindings();
        }
        if (!built && open)
        {
            graph.Fail(state.result.code, state.result.message);
        }
    }
    else if (open)
    {
        graph.Fail(RDGErrorCode::eLifecycle, "Recursive renderer build");
    }
    return built;
}

bool Renderer::Prepare(uint64_t view, std::span<const RenderInput> inputs)
{
    State& state    = *m_state;
    bool   prepared = false;
    if (State::Operation operation{state})
    {
        HistoryUpdates updates{view, ++state.frame};
        prepared = state.BuildStandalone(inputs, updates) && state.context.Prepare(*state.standalone);
        state.Finish(updates, {});
    }
    return prepared;
}

RDGSubmission Renderer::Render(uint64_t                     view,
                               std::span<const RenderInput> inputs,
                               RHIViewport*                 viewport,
                               const RDGSubmitOptions&      options)
{
    State&        state = *m_state;
    RDGSubmission submission;
    if (State::Operation operation{state})
    {
        HistoryUpdates updates{view, ++state.frame};
        const bool     built = state.BuildStandalone(inputs, updates);
        if (built)
        {
            submission = state.context.Submit(*state.standalone, viewport, options);
        }
        state.Finish(updates, submission);
    }
    return submission;
}

bool Renderer::Poll(bool wait)
{
    bool healthy = false;
    if (!m_state->active)
    {
        m_state->active = true;
        healthy         = m_state->Resolve(wait);
        m_state->active = false;
    }
    return healthy;
}

const std::string& Renderer::GetError() const
{
    return m_state->result.message;
}

const RenderDiagnostic& Renderer::GetDiagnostic() const
{
    return m_state->diagnostic;
}
} // namespace zen::rc
