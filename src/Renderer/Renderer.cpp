#include "ZenRender/Renderer/Renderer.h"
#include "RenderPlan.h"

namespace zen::rc
{
namespace
{
using detail::FeaturePlan;
using detail::FindNamed;
using detail::kUnbound;
using Slot = std::variant<std::monostate, const void*, RDGTexture, RDGBuffer>;

bool IsWrittenTarget(RenderGraph& graph, RDGResource resource)
{
    RDGResourceInfo info;
    return graph.GetResourceManager()->GetResourceInfo(resource, info) && info.lifeCycle == RDGResourceLifeCycle::eImported
        && info.version > 0;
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
    return valid;
}

struct LiveView
{
    uint64_t                             id;
    HeapVector<UniquePtr<RenderFeature>> features;
};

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
    HeapVector<RDGResource>& historyWrites;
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
        if (const void* const* host = std::get_if<const void*>(&slot))
        {
            value = *host;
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

bool RenderBuild::TrackHistory(RDGResource written)
{
    const bool valid = m_access.result && Graph().GetResult() && IsWrittenTarget(Graph(), written);
    if (valid)
    {
        m_access.historyWrites.push_back(written);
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
    explicit State(RDGContext& device) : context(device), graph(device, "Renderer") {}

    RDGContext&                context;
    detail::RenderPlan         plan;
    HeapVector<LiveView>       views;
    HeapVector<HistoryUpdates> pending;
    HeapVector<Slot>           slots;
    HeapVector<RDGResource>    historyWrites;
    RenderGraph                graph;
    RDGResult                  result;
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
                owner->active = true;
                owner->result = {};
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
                slots[index] = input.Value();
            }
        }
        return bool(result);
    }

    bool BuildStep(const FeaturePlan& step, RenderFeature& feature, HistoryUpdates& updates)
    {
        const void* const* gate    = step.enabledBy != kUnbound ? std::get_if<const void*>(&slots[step.enabledBy]) : nullptr;
        const bool         enabled = !gate || *static_cast<const bool*>(*gate);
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
            if (result)
            {
                RenderBuild::Access access{graph, step, slots, updates, historyWrites, result};
                RenderBuild         build(access);
                const size_t        firstWrite = historyWrites.size();
                const bool          built      = feature.Build(build);
                if (historyWrites.size() != firstWrite)
                {
                    updates.features.push_back(&feature);
                }
                if (!graph.GetResult())
                {
                    result.Fail(graph.GetResult().code, graph.GetResult().message);
                }
                if (!built)
                {
                    result.CheckFormat(false, RDGErrorCode::eCallback, "Feature '{}' failed to build", step.name.CStr());
                }
            }
        }

        for (size_t i = 0; i < step.type.outputs.size() && result; ++i)
        {
            Slot&             output = slots[step.firstOutput + i];
            const RenderPort& port   = step.type.outputs[i];
            if (!enabled)
            {
                output = slots[step.bypass[i]];
            }
            const bool valid = enabled ? !std::holds_alternative<std::monostate>(output) : Matches(graph, port, output);
            if (!valid)
            {
                result.CheckFormat(false, RDGErrorCode::eBinding, "Missing or invalid output '{}.{}'", step.name.CStr(),
                                   port.name.CStr());
            }
        }
        return bool(result);
    }

    // A later builder may advance the same allocation. Check only after all branches have run,
    // before any result or history update can be handed off to the executor.
    bool ValidatePersistentWrites()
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
                if (!result.Check(IsWrittenTarget(graph, written) && resources.IsFinalVersion(written), RDGErrorCode::eVersion,
                                  "A required result must select the final imported write"))
                {
                    break;
                }
            }
        }
        return bool(result);
    }

    bool Build(std::span<const RenderInput> inputs, HistoryUpdates& updates)
    {
        LiveView* view = FindView(updates.view);
        if (result.CheckFormat(view != nullptr, RDGErrorCode::eLifecycle, "Unknown view {}", updates.view)
            && result.Check(Resolve(false), RDGErrorCode::eSubmission, "RDG submissions are blocked") && Bind(inputs)
            && graph.Begin())
        {
            for (size_t step : plan.order)
            {
                if (!BuildStep(plan.steps[step], *view->features[step], updates))
                {
                    break;
                }
            }
            if (result && ValidatePersistentWrites())
            {
                graph.End();
            }
        }
        historyWrites.clear();
        if (!graph.GetResult())
        {
            result.Fail(graph.GetResult().code, graph.GetResult().message);
        }
        return bool(result);
    }

    void Finish(HistoryUpdates& updates, const RDGSubmission& submission)
    {
        if (!graph.GetResult())
        {
            result.Fail(graph.GetResult().code, graph.GetResult().message);
        }
        // No borrowed host pointer, callback capture or build handle crosses this synchronous API boundary.
        for (Slot& slot : slots)
        {
            slot = std::monostate{};
        }
        graph.Reset();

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

bool Renderer::Configure(const RenderPipeline&        pipeline,
                         const RenderFeatureRegistry& registry,
                         std::span<const NameID>      capabilities)
{
    State& state      = *m_state;
    bool   configured = false;
    if (State::Operation operation{state})
    {
        detail::RenderPlan plan;
        if (state.result.Check(state.views.empty() && state.context.IsValid(), RDGErrorCode::eLifecycle,
                               "Configure requires a valid context with no registered views")
            && plan.Compile(pipeline, registry, capabilities, state.result.message))
        {
            state.plan = std::move(plan);
            state.slots.resize(state.plan.slotCount);
            configured = true;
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
            candidate.features.reserve(state.plan.steps.size());
            for (const FeaturePlan& step : state.plan.steps)
            {
                UniquePtr<RenderFeature> feature = step.type.create(step.type.defaults);
                if (!state.result.CheckFormat(bool(feature), RDGErrorCode::eCallback, "Failed to instantiate '{}'",
                                              step.name.CStr()))
                {
                    break;
                }
                candidate.features.push_back(std::move(feature));
            }
            if (state.result)
            {
                state.views.push_back(std::move(candidate));
                added = true;
            }
        }
    }
    return added;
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

bool Renderer::Prepare(uint64_t view, std::span<const RenderInput> inputs)
{
    State& state    = *m_state;
    bool   prepared = false;
    if (State::Operation operation{state})
    {
        HistoryUpdates updates{view, ++state.frame};
        prepared = state.Build(inputs, updates) && state.context.Prepare(state.graph);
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
        const bool     built = state.Build(inputs, updates);
        if (built)
        {
            submission = state.context.Submit(state.graph, viewport, options);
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
} // namespace zen::rc
