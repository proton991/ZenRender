#pragma once

#include "ZenRender/Renderer/RenderPipeline.h"

namespace zen::rc
{
class RenderInput
{
public:
    // Only lvalues. Keep inputs alive through the call and any later recording that borrows them.
    template <class T> static RenderInput Bind(NameID name, T& value)
    {
        return {RenderPort::Host<T>(name), std::addressof(value)};
    }
    const RenderPort& Port() const
    {
        return m_port;
    }
    const void* Value() const
    {
        return m_value;
    }

private:
    RenderInput(RenderPort port, const void* value) : m_port(port), m_value(value) {}
    RenderPort  m_port;
    const void* m_value;
};

class RenderBuild
{
public:
    RenderGraph& Graph() const;
    NameID       Instance() const;
    uint64_t     View() const;
    uint64_t     Frame() const;

    template <class T> const T* Input(NameID name) const
    {
        return static_cast<const T*>(Read(name, typeid(T)));
    }
    RDGTexture Texture(NameID name) const;
    RDGBuffer  Buffer(NameID name) const;
    bool       Output(NameID name, RDGTexture value);
    bool       Output(NameID name, RDGBuffer value);
    // Host intermediates must outlive all consuming steps. Use feature or host storage,
    // never a local from the producing feature's Build method.
    template <class T> bool Output(NameID name, T& value)
    {
        return WriteHost(RenderInput::Bind(name, value));
    }
    // Render/Prepare only. Requires an explicit imported write so RDG keeps the producing pass live.
    bool TrackHistory(RDGResource written);

private:
    friend class Renderer;
    struct Access;
    explicit RenderBuild(Access& access) : m_access(access) {}
    const void* Read(NameID name, std::type_index type) const;
    bool        WriteHost(const RenderInput& input);
    Access&     m_access;
};

// All methods including callbacks run on the render owner. Destroy before the borrowed context.
// The host controls BeginFrame/EndFrame and device retirement.
class Renderer
{
public:
    explicit Renderer(RDGContext& context);
    ~Renderer();
    Renderer(const Renderer&)            = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Replace at a safe frame boundary, after host graphs using the old views have finished recording.
    // All views change together. Compatible keyed instances retain their histories.
    // A failed edit leaves the current views intact.
    bool Configure(const RenderPipeline& pipeline, std::span<const NameID> capabilities = {});
    bool Configure(const RenderPipeline&        pipeline,
                   const RenderFeatureRegistry& registry,
                   std::span<const NameID>      capabilities = {});
    bool AddView(uint64_t view);
    bool HasView(uint64_t view) const;
    bool RemoveView(uint64_t view);
    // Append passes to an open graph. The host owns submission and history.
    // Failure invalidates the open graph. Start a fresh build before retrying.
    bool                    Build(RenderGraph& graph, uint64_t view, std::span<const RenderInput> inputs);
    bool                    Prepare(uint64_t view, std::span<const RenderInput> inputs);
    RDGSubmission           Render(uint64_t                     view,
                                   std::span<const RenderInput> inputs,
                                   RHIViewport*                 viewport = nullptr,
                                   const RDGSubmitOptions&      options  = {});
    bool                    Poll(bool wait = false);
    const std::string&      GetError() const;
    const RenderDiagnostic& GetDiagnostic() const;

private:
    struct State;
    UniquePtr<State> m_state;
};
} // namespace zen::rc
