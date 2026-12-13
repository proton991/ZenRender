#include "ZenRender/Renderer/Renderer.h"
#include "ZenRender/RDG/RDGDebugSnapshot.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
struct RendererDevice
{
    test::fake::DestructionLog log;
    test::fake::TestRHI* const rhi = ZEN_NEW() test::fake::TestRHI(log);
    RHICommandListExecutor     executor{rhi, RHIExecutionMode::eInline};
    RDGContext                 context{executor};
    Renderer                   renderer{context};

    RHIResourcePtr<RHIBuffer> Buffer(RHIBufferUsageFlagBits usage)
    {
        RHIBufferCreateInfo info{};
        info.size         = 128;
        info.allocateType = RHIBufferAllocateType::eGPU;
        info.usageFlags.SetFlag(usage);
        return RHIResourcePtr<RHIBuffer>::Adopt(executor.CreateBuffer(info));
    }
};

UniquePtr<RenderFeature> NoFeature(std::span<const RenderParameter>)
{
    return {};
}

TEST(RenderPipeline, ConfigurationChecksFeatureContractsBeforeInstantiation)
{
    RendererDevice        device;
    RenderFeatureRegistry registry;
    const DataFormat      hdr = DataFormat::eR16G16B16A16SFloat;
    ASSERT_TRUE(registry.Register({"Seed", {}, {RenderPort::Texture("Color", hdr)}, {}, {}, NoFeature}));
    ASSERT_TRUE(registry.Register({"ColorFilter",
                                   {RenderPort::Texture("Source", hdr)},
                                   {RenderPort::Texture("Result", hdr)},
                                   {{"Taps", 2u, 1, 8}},
                                   {"FilterShader"},
                                   NoFeature}));
    ASSERT_TRUE(registry.Register({"Mask", {}, {RenderPort::Texture("Bits", DataFormat::eR32UInt)}, {}, {}, NoFeature}));
    RenderPipeline pipeline;
    pipeline.inputs = {RenderPort::Host<bool>("Enabled")};
    pipeline.steps  = {
        {"A", "ColorFilter", {{"Source", {"B", "Result"}}}, {{"Taps", 4u}}, "Enabled", {{"Result", {"Base", "Color"}}}},
        {"B", "ColorFilter", {{"Source", {"Base", "Color"}}}},
        {"Base", "Seed"},
        {"Mask", "Mask"}};
    pipeline.results = {{"A", "Result"}};
    const NameID caps[]{"FilterShader"};
    EXPECT_FALSE(device.renderer.Configure(pipeline, registry));
    ASSERT_TRUE(device.renderer.Configure(pipeline, registry, caps)) << device.renderer.GetError();

    RenderPipeline broken = pipeline;
    broken.steps[0].bypass.clear();
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_EQ(device.renderer.GetDiagnostic().instance, NameID("A"));
    EXPECT_EQ(device.renderer.GetDiagnostic().port, NameID("Result"));
    broken                           = pipeline;
    broken.steps[1].inputs[0].source = {"A", "Result"};
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_NE(device.renderer.GetError().find("cycle"), std::string::npos);
    broken                           = pipeline;
    broken.steps[1].inputs[0].source = {"Mask", "Bits"};
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_EQ(device.renderer.GetDiagnostic().instance, NameID("B"));
    EXPECT_EQ(device.renderer.GetDiagnostic().port, NameID("Source"));
    broken                              = pipeline;
    broken.steps[0].parameters[0].value = 4.5f;
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    broken.steps[0].parameters[0].value = 9u;
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_EQ(device.renderer.GetDiagnostic().port, NameID("Taps"));
    broken = pipeline;
    broken.results.emplace_back(RenderSource{"A", "Removed"});
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_FALSE(device.renderer.AddView(1)); // The registered factory declined instantiation.
}

struct CopyRequest
{
    RHIBuffer* source;
    RHIBuffer* destination;
    bool       omitWriter{false};
    bool       staleOutput{false};
    bool       trackFirst{true};
    bool       automatic{false};
};

class CopyFeature final : public RenderFeature
{
public:
    CopyFeature(uint32_t bytes, HeapVector<RenderEvent>& events, bool overwrite) :
        m_bytes(bytes), m_events(events), m_overwrite(overwrite)
    {}

    bool Build(RenderBuild& build) override
    {
        const CopyRequest* request = build.Input<CopyRequest>("Request");
        bool               valid   = request != nullptr;
        if (request && request->staleOutput)
        {
            valid = build.Output("Copy", m_last);
        }
        else if (request)
        {
            RDGResourceManager& resources = *build.Graph().GetResourceManager();
            const RDGBuffer     source    = resources.ImportBuffer(request->source, RDGImportContents::eDefined);
            const RDGBuffer     previous  = m_overwrite
                                              ? build.Buffer("Previous")
                                              : resources.ImportBuffer(request->destination, RDGImportContents::eUndefined);
            m_last                        = request->automatic ? previous : resources.CreateVersion(previous);
            if (!request->omitWriter)
            {
                build.Graph().AddTransferPass("Copy").CopyBuffer(source, m_last, {0, 0, m_bytes});
            }
            valid = ((!m_overwrite && !request->trackFirst) || build.TrackHistory(m_last)) && build.Output("Copy", m_last);
        }
        return valid;
    }

    void OnSubmission(uint64_t, RenderEvent event) override
    {
        m_events.push_back(event);
    }

private:
    uint32_t                 m_bytes;
    HeapVector<RenderEvent>& m_events;
    bool                     m_overwrite;
    RDGBuffer                m_last; // Intentionally stale for the negative test.
};

RenderFeatureType CopyType(HeapVector<RenderEvent>& events, bool overwrite)
{
    RenderFeatureType type;
    type.name   = overwrite ? "Overwrite" : "Transfer";
    type.inputs = {RenderPort::Host<CopyRequest>("Request")};
    if (overwrite)
    {
        type.inputs.push_back(RenderPort::Buffer("Previous"));
    }
    type.outputs  = {RenderPort::Buffer("Copy")};
    type.defaults = {{"Bytes", 512u}};
    type.create   = [&events, overwrite](std::span<const RenderParameter> parameters) {
        return MakeUnique<CopyFeature>(*std::get_if<uint32_t>(&parameters[0].value), events, overwrite);
    };
    return type;
}

TEST(RenderPipeline, BindingAndProducerFailuresDoNotSubmitOrPublishHistory)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderFeatureRegistry   registry;
    ASSERT_TRUE(registry.Register(CopyType(events, false)));
    RenderPipeline pipeline;
    pipeline.inputs  = {RenderPort::Host<CopyRequest>("Buffers")};
    pipeline.steps   = {{"Save", "Transfer", {{"Request", {{}, "Buffers"}}}, {{"Bytes", 64u}}}};
    pipeline.results = {{"Save", "Copy"}};
    ASSERT_TRUE(device.renderer.Configure(pipeline, registry)) << device.renderer.GetError();
    ASSERT_TRUE(device.renderer.AddView(17));
    RHIResourcePtr<RHIBuffer> source      = device.Buffer(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    RHIResourcePtr<RHIBuffer> destination = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    CopyRequest               request{source.Get(), destination.Get(), true};
    const RenderInput         mistyped[]{RenderInput::Bind("Buffers", source)};
    const RenderInput         inputs[]{RenderInput::Bind("Buffers", request)};
    EXPECT_FALSE(device.renderer.Render(17, mistyped).IsSubmitted());
    EXPECT_FALSE(device.renderer.Render(17, inputs).IsSubmitted());
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0], RenderEvent::eDiscarded);
    EXPECT_EQ(device.rhi->submissionAttempts, 0u);
    request.omitWriter = false;
    ASSERT_TRUE(device.renderer.Render(17, inputs).IsSubmitted()) << device.renderer.GetError();
    request.staleOutput = true;
    EXPECT_FALSE(device.renderer.Render(17, inputs).IsSubmitted());
    EXPECT_EQ(device.rhi->submissionAttempts, 1u);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[1], RenderEvent::eAccepted);
    RenderGraph graph(device.context, "Host");
    ASSERT_TRUE(graph.Begin());
    request.staleOutput = false;
    EXPECT_FALSE(device.renderer.Build(graph, 17, inputs)); // Only the submission owner can track history.
    EXPECT_EQ(graph.GetResult().code, RDGErrorCode::eLifecycle);
    EXPECT_FALSE(graph.End());
    EXPECT_FALSE(device.context.Submit(graph).IsSubmitted());
    EXPECT_EQ(events.size(), 2u);
    request.trackFirst = false;
    ASSERT_TRUE(graph.Begin());
    ASSERT_TRUE(device.renderer.Build(graph, 17, inputs)) << device.renderer.GetError();
    ASSERT_TRUE(graph.End());
    ASSERT_TRUE(device.context.Prepare(graph));
    ASSERT_TRUE(device.renderer.RemoveView(17));
    ASSERT_TRUE(device.renderer.AddView(17));
    request.trackFirst = true;
    EXPECT_TRUE(device.renderer.Render(17, inputs).IsSubmitted()) << device.renderer.GetError();
}

TEST(RenderPipeline, NestedAssetPreservesWiringBoundsInstancesAndLiveViewsAcrossFailedEdits)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderPipeline          graph;
    const RenderSource      left    = graph.AddInput<CopyRequest>("Left");
    const RenderSource      right   = graph.AddInput<CopyRequest>("Right");
    const RenderPort        request = RenderPort::Host<CopyRequest>("Request");
    const RenderPort        output  = RenderPort::Buffer("Copy");
    const RenderConnection  input{"Request", {{}, "Request"}};
    const RenderParameter   size{"Bytes", 32u, 1, 128};
    const RenderParameter   exposed{"Bytes", 0u, {}, {}, "Bytes"};
    graph.subgraphs = {
        {"Block", {request}, {output}, {{"Copy", "Transfer", {input}, {exposed}}}, {{"Copy", {"Copy", "Copy"}}}, {size}},
        {"Pair", {request}, {output}, {{"Inner", "Block", {input}, {exposed}}}, {{"Copy", {"Inner", "Copy"}}}, {size}}};
    graph.steps   = {{"A", "Pair", {{"Request", left}}}, {"B", "Pair", {{"Request", right}}, {{"Bytes", 64u}}}};
    graph.results = {{"B", "Copy"}, {"A", "Copy"}};
    std::string bytes;
    std::string error;
    EXPECT_FALSE(graph.Save(bytes, error)); // RTTI names are never persisted.
    ASSERT_TRUE(graph.registry.RegisterHost<CopyRequest>("test.CopyRequest"));
    ASSERT_TRUE(graph.registry.Register(CopyType(events, false)));
    ASSERT_TRUE(graph.Save(bytes, error)) << error;

    RenderPipeline restored;
    ASSERT_TRUE(restored.Load(bytes, graph.registry, error)) << error;
    std::string saved;
    ASSERT_TRUE(restored.Save(saved, error)) << error;
    EXPECT_EQ(bytes, saved);
    EXPECT_FALSE(restored.Load(bytes, {}, error));
    EXPECT_FALSE(restored.Load(std::string_view(bytes).substr(0, bytes.size() - 1), graph.registry, error));
    EXPECT_FALSE(restored.Load(bytes + "extra", graph.registry, error));
    saved[4] = 99;
    EXPECT_FALSE(restored.Load(saved, graph.registry, error));
    saved = bytes;
    saved.replace(8, 4, 4, '\xff'); // A forged host input count must be rejected before allocation.
    EXPECT_FALSE(restored.Load(saved, graph.registry, error));
    RenderDiagnostic   diagnostic;
    HeapVector<NameID> requested;
    ASSERT_TRUE(restored.Validate(diagnostic, {},
                                  [&requested](NameID path, const RenderFeatureType&, bool gated, bool result, bool feeds) {
                                      if (result && !gated && feeds)
                                      {
                                          requested.push_back(path);
                                      }
                                  }))
        << diagnostic.message;
    EXPECT_EQ(requested.size(), 2u);
    ASSERT_TRUE(device.renderer.Configure(restored)) << device.renderer.GetError();
    ASSERT_TRUE(device.renderer.AddView(7));
    ASSERT_TRUE(device.renderer.AddView(9));
    restored.steps[1].parameters[0].value = 129u;
    EXPECT_FALSE(device.renderer.Configure(restored));
    EXPECT_EQ(device.renderer.GetDiagnostic().instance, NameID("B"));
    restored                            = graph;
    restored.subgraphs[0].steps[0].type = "Pair";
    EXPECT_FALSE(device.renderer.Configure(restored));
    EXPECT_NE(device.renderer.GetError().find("Recursive"), std::string::npos);
    restored                                        = graph;
    restored.subgraphs[0].steps[0].inputs[0].source = {{}, "Wrong"};
    EXPECT_FALSE(device.renderer.Configure(restored));
    EXPECT_EQ(device.renderer.GetDiagnostic().instance, NameID("A/Inner/Copy"));
    EXPECT_EQ(device.renderer.GetDiagnostic().port, NameID("Request"));

    // A late factory failure on the second view cannot publish a half-replaced set of views.
    RenderFeatureType failing  = CopyType(events, false);
    int               attempts = 0;
    failing.create             = [&events, &attempts](std::span<const RenderParameter>) -> UniquePtr<RenderFeature> {
        return ++attempts == 3 ? UniquePtr<CopyFeature>{} : MakeUnique<CopyFeature>(1u, events, false);
    };
    RenderFeatureRegistry alternate;
    ASSERT_TRUE(alternate.Register(failing));
    EXPECT_FALSE(device.renderer.Configure(graph, alternate));
    EXPECT_EQ(attempts, 3);

    const RHIResourcePtr<RHIBuffer> source = device.Buffer(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    const RHIResourcePtr<RHIBuffer> first  = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    const RHIResourcePtr<RHIBuffer> second = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    const CopyRequest               a{source.Get(), first.Get(), false, false, false};
    const CopyRequest               b{source.Get(), second.Get(), false, false, false};
    const RenderInput               inputs[]{RenderInput::Bind("Right", b), RenderInput::Bind("Left", a)};
    for (uint64_t id : {7u, 9u})
    {
        RDGDebugSnapshot snapshot;
        ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(id, inputs, nullptr, {.capture = &snapshot})))
            << device.renderer.GetError();
        ASSERT_EQ(snapshot.passes.size(), 2u);
        EXPECT_EQ(snapshot.passes[0].featureInstance, "A/Inner/Copy");
        EXPECT_EQ(snapshot.passes[1].featureInstance, "B/Inner/Copy");
        EXPECT_EQ(snapshot.passes[1].view, id);
        const test::fake::TestContext& commands =
            snapshot.mode == RDGDebugExecutionMode::Transfer ? device.rhi->transfer : device.rhi->graphics;
        const size_t count = commands.bufferCopies.size();
        ASSERT_GE(count, 2u);
        EXPECT_EQ(commands.bufferCopies[count - 2].size, 32u);
        EXPECT_EQ(commands.bufferCopies[count - 1].size, id == 7 ? 64u : 96u);
        EXPECT_EQ(commands.bufferCopyDestinations.back(), second.Get());
        if (id == 7)
        {
            graph.steps[1].parameters[0].value = 96u;
            ASSERT_TRUE(device.renderer.Configure(graph));
        }
    }
}

TEST(RenderPipeline, MigratesFlatSchemaBeforeValidation)
{
    // Hand-authored v1 fixture: no host inputs, one Seed feature, no gate, result A.Color.
    constexpr char v2[]    = "ZRFG\2\0\0\0";
    constexpr char asset[] = "ZRFG\1\0\0\0"
                             "\0\0\0\0"
                             "\1\0\0\0"
                             "\1\0\0\0A"
                             "\4\0\0\0Seed"
                             "\0\0\0\0"
                             "\0\0\0\0"
                             "\0\0\0\0"
                             "\0\0\0\0"
                             "\1\0\0\0"
                             "\1\0\0\0A"
                             "\5\0\0\0Color"
                             "\0\0\0\0";
    RenderPipeline graph;
    ASSERT_TRUE(graph.registry.Register({"Seed", {}, {RenderPort::Texture("Color")}, {}, {}, NoFeature}));
    std::string error;
    ASSERT_TRUE(graph.Load({asset, sizeof(asset) - 1}, graph.registry, error)) << error;
    RenderDiagnostic diagnostic;
    EXPECT_TRUE(graph.Validate(diagnostic)) << diagnostic.message;
    std::string upgraded;
    ASSERT_TRUE(graph.Save(upgraded, error));
    EXPECT_TRUE(upgraded.starts_with(std::string_view(v2, sizeof(v2) - 1)));
}

TEST(RenderPipeline, GatedGroupForwardsBufferAndTracksOnlyTheSelectedHistory)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderPipeline          graph;
    ASSERT_TRUE(graph.registry.Register(CopyType(events, false)));
    ASSERT_TRUE(graph.registry.Register(CopyType(events, true)));
    const RenderPort unused = RenderPort::Texture("Out", DataFormat::eR32UInt);
    ASSERT_TRUE(graph.registry.Register({"Unused", {}, {unused}, {}, {}, NoFeature, true}));
    graph.inputs = {RenderPort::Host<CopyRequest>("Buffers"), RenderPort::Host<bool>("Enabled")};
    const RenderConnection request{"Request", {{}, "Buffers"}};
    const RenderSource     first{"First", "Copy"};
    // The detached group and the unused output of a live group must both prune the
    // declining factory, including the unused group input and its bypass producer.
    graph.subgraphs = {
        {"PureGroup", {}, {unused}, {{"Pure", "Unused"}}, {{"Out", {"Pure", "Out"}}}},
        {"Layer",
         {RenderPort::Host<CopyRequest>("Request"), RenderPort::Buffer("Source"), unused},
         {unused, RenderPort::Buffer("Result")},
         {{"Branch", "PureGroup"},
          {"Write", "Overwrite", {{"Request", {{}, "Request"}}, {"Previous", {{}, "Source"}}}, {{"Bytes", 64u}}}},
         {{"Out", {"Branch", "Out"}}, {"Result", {"Write", "Copy"}}}}};
    graph.steps   = {{"Last",
                      "Layer",
                      {request, {"Source", first}, {"Out", {"Pure", "Out"}}},
                      {},
                      "Enabled",
                      {{"Out", {"Pure", "Out"}}, {"Result", first}}},
                     {"First", "Transfer", {request}, {{"Bytes", 32u}}},
                     {"DetachedGroup", "PureGroup"},
                     {"Pure", "Unused"}};
    graph.results = {{"Last", "Result"}};
    ASSERT_TRUE(device.renderer.Configure(graph)) << device.renderer.GetError();
    ASSERT_TRUE(device.renderer.AddView(1)); // The unused factory would have failed.
    const RHIResourcePtr<RHIBuffer> source      = device.Buffer(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    const RHIResourcePtr<RHIBuffer> destination = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    const CopyRequest               buffers{source.Get(), destination.Get(), false, false, false};
    bool                            enabled = false;
    const RenderInput               inputs[]{RenderInput::Bind("Buffers", buffers), RenderInput::Bind("Enabled", enabled)};
    RDGDebugSnapshot                snapshot;
    ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(1, inputs, nullptr, {.capture = &snapshot})));
    EXPECT_TRUE(events.empty());
    ASSERT_EQ(snapshot.passes.size(), 1u);
    EXPECT_EQ(snapshot.passes[0].featureInstance, "First");
    enabled = true;
    ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(1, inputs, nullptr, {.capture = &snapshot})));
    ASSERT_EQ(snapshot.passes.size(), 2u);
    EXPECT_EQ(snapshot.passes[1].featureInstance, "Last/Write");
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events.back(), RenderEvent::eAccepted);
    graph.steps[0].disabled = true;
    ASSERT_TRUE(device.renderer.Configure(graph));
    ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(1, inputs)));
    EXPECT_EQ(events.size(), 1u);

    // A policy can distinguish a detached side effect from a producer feeding a nested result.
    graph.steps[0].disabled  = false;
    graph.steps[0].enabledBy = {};
    graph.steps[0].bypass.clear();
    RenderFeatureType seed = CopyType(events, false);
    seed.name              = "Seed";
    seed.allowCulling      = true;
    ASSERT_TRUE(graph.registry.Register(std::move(seed)));
    graph.subgraphs.push_back(
        {"History",
         {RenderPort::Host<CopyRequest>("Request")},
         {},
         {{"Seed", "Seed", {{"Request", {{}, "Request"}}}, {{"Bytes", 32u}}},
          {"Update", "Overwrite", {{"Request", {{}, "Request"}}, {"Previous", {"Seed", "Copy"}}}, {{"Bytes", 64u}}}}});
    graph.steps.push_back({"Detached", "History", {{"Request", graph.AddInput<CopyRequest>("HistoryBuffers")}}});
    RenderDiagnostic   diagnostic;
    HeapVector<NameID> dependencies;
    ASSERT_TRUE(graph.Validate(diagnostic, {},
                               [&dependencies](NameID path, const RenderFeatureType&, bool, bool result, bool feeds) {
                                   if (feeds && !result)
                                   {
                                       dependencies.push_back(path);
                                   }
                               }))
        << diagnostic.message;
    ASSERT_EQ(dependencies.size(), 1u);
    EXPECT_EQ(dependencies.front(), NameID("First"));
    ASSERT_TRUE(device.renderer.Configure(graph)) << device.renderer.GetError();
    const RHIResourcePtr<RHIBuffer> history = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    const CopyRequest               other{source.Get(), history.Get(), false, false, false};
    const RenderInput               withHistory[]{inputs[0], inputs[1], RenderInput::Bind("HistoryBuffers", other)};
    ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(1, withHistory, nullptr, {.capture = &snapshot})))
        << device.renderer.GetError();
    ASSERT_EQ(snapshot.passes.size(), 4u);
    EXPECT_EQ(events.size(), 3u); // Both the requested branch and the detached history writer ran.

    // Only First can run. Neither the disabled feature nor its primary producer
    // can be constructed, so retaining either factory would reject this edit.
    ASSERT_TRUE(graph.registry.Register({"Bypass", {unused}, {RenderPort::Buffer("Copy")}, {}, {}, NoFeature}));
    graph.steps   = {{"First", "Transfer", {request}, {{"Bytes", 32u}}},
                     {"Pure", "Unused"},
                     {"Last", "Bypass", {{"Out", {"Pure", "Out"}}}, {}, {}, {{"Copy", first}}, true}};
    graph.results = {{"Last", "Copy"}};
    ASSERT_TRUE(device.renderer.Configure(graph)) << device.renderer.GetError();
    ASSERT_TRUE(device.context.WaitForCompletion(device.renderer.Render(1, withHistory, nullptr, {.capture = &snapshot})));
    ASSERT_EQ(snapshot.passes.size(), 1u);
    EXPECT_EQ(snapshot.passes.front().featureInstance, "First");
}

class SelectCopy final : public RenderFeature
{
public:
    bool Build(RenderBuild& build) override
    {
        const CopyRequest* request = build.Input<CopyRequest>("Request");
        bool               valid   = request != nullptr;
        if (valid)
        {
            m_selected            = *request;
            m_selected.trackFirst = false;
            m_selected.automatic  = true;
            valid                 = build.Output("Selected", m_selected);
        }
        return valid;
    }

private:
    CopyRequest m_selected{};
};

TEST(RenderPipeline, HostGraphRequiresANewWriterAndKeepsSurroundingPasses)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderFeatureRegistry   registry;
    ASSERT_TRUE(registry.Register(CopyType(events, false)));
    ASSERT_TRUE(registry.Register({"Select",
                                   {RenderPort::Host<CopyRequest>("Request")},
                                   {RenderPort::Host<CopyRequest>("Selected")},
                                   {},
                                   {},
                                   [](std::span<const RenderParameter>) { return MakeUnique<SelectCopy>(); }}));
    RenderPipeline pipeline;
    pipeline.inputs  = {RenderPort::Host<CopyRequest>("Buffers")};
    pipeline.steps   = {{"Save", "Transfer", {{"Request", {"Setup", "Selected"}}}, {{"Bytes", 64u}}},
                        {"Setup", "Select", {{"Request", {{}, "Buffers"}}}}};
    pipeline.results = {{"Setup", "Selected"}};
    EXPECT_FALSE(device.renderer.Configure(pipeline, registry)); // A borrowed value cannot be a frame result.
    pipeline.results = {{"Save", "Copy"}};
    ASSERT_TRUE(device.renderer.Configure(pipeline, registry)) << device.renderer.GetError();
    ASSERT_TRUE(device.renderer.AddView(17));
    RHIResourcePtr<RHIBuffer> source      = device.Buffer(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    RHIResourcePtr<RHIBuffer> destination = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    CopyRequest               request{source.Get(), destination.Get(), true};
    const RenderInput         inputs[]{RenderInput::Bind("Buffers", request)};
    RenderGraph               graph(device.context, "Host");
    EXPECT_FALSE(device.renderer.Build(graph, 17, inputs)); // No open recording.
    ASSERT_TRUE(graph.Begin());
    graph.AddTransferPass("Before").CopyBuffer(source.Get(), destination.Get(), {0, 0, 64});
    EXPECT_FALSE(device.renderer.Build(graph, 17, inputs));
    EXPECT_EQ(graph.GetResult().code, RDGErrorCode::eVersion);
    EXPECT_FALSE(graph.End());

    request.omitWriter = false;
    EXPECT_FALSE(device.renderer.Prepare(17, inputs)); // Standalone builds still require explicit versions.
    ASSERT_TRUE(graph.Begin());
    graph.AddTransferPass("Before").CopyBuffer(source.Get(), destination.Get(), {0, 0, 64});
    ASSERT_TRUE(device.renderer.Build(graph, 17, inputs)) << device.renderer.GetError();
    graph.AddTransferPass("After").CopyBuffer(source.Get(), destination.Get(), {0, 64, 64});
    ASSERT_TRUE(graph.End());
    ASSERT_TRUE(device.context.Prepare(graph)) << graph.GetResult().message;
    EXPECT_EQ(device.rhi->submissionAttempts, 0u);
    RDGDebugSnapshot snapshot;
    ASSERT_TRUE(device.context.WaitForCompletion(device.context.Submit(graph, nullptr, {.capture = &snapshot})))
        << graph.GetResult().message;
    EXPECT_EQ(device.rhi->submissionAttempts, 1u);
    ASSERT_EQ(snapshot.passes.size(), 3u);
    EXPECT_TRUE(snapshot.passes.front().instanceLabel.empty());
    EXPECT_EQ(snapshot.passes[1].instanceLabel, "Save");
    EXPECT_TRUE(snapshot.passes.back().instanceLabel.empty());
    EXPECT_TRUE(events.empty());
}

TEST(RenderPipeline, DownstreamOverwriteInvalidatesEarlierHistoryAndRequiredResult)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderFeatureRegistry   registry;
    ASSERT_TRUE(registry.Register(CopyType(events, false)));
    ASSERT_TRUE(registry.Register(CopyType(events, true)));
    RHIResourcePtr<RHIBuffer> source      = device.Buffer(RHIBufferUsageFlagBits::eTransferSrcBuffer);
    RHIResourcePtr<RHIBuffer> destination = device.Buffer(RHIBufferUsageFlagBits::eTransferDstBuffer);
    CopyRequest               request{source.Get(), destination.Get()};
    const RenderInput         inputs[]{RenderInput::Bind("Buffers", request)};
    RenderPipeline            pipeline;
    pipeline.inputs = {RenderPort::Host<CopyRequest>("Buffers")};
    const RenderConnection buffers{"Request", {{}, "Buffers"}};
    pipeline.steps   = {{"First", "Transfer", {buffers}, {{"Bytes", 64u}}},
                        {"Last", "Overwrite", {buffers, {"Previous", {"First", "Copy"}}}, {{"Bytes", 64u}}}};
    pipeline.results = {{"Last", "Copy"}};
    ASSERT_TRUE(device.renderer.Configure(pipeline, registry));
    ASSERT_TRUE(device.renderer.AddView(1));
    EXPECT_FALSE(device.renderer.Render(1, inputs).IsSubmitted()); // The first tracked write was overwritten.
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0], RenderEvent::eDiscarded);
    EXPECT_EQ(events[1], RenderEvent::eDiscarded);
    EXPECT_EQ(device.rhi->submissionAttempts, 0u);

    request.trackFirst = false;
    ASSERT_TRUE(device.renderer.Render(1, inputs).IsSubmitted()) << device.renderer.GetError();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events.back(), RenderEvent::eAccepted);
    ASSERT_TRUE(device.renderer.RemoveView(1));
    pipeline.results = {{"First", "Copy"}};
    ASSERT_TRUE(device.renderer.Configure(pipeline, registry));
    ASSERT_TRUE(device.renderer.AddView(1));
    EXPECT_FALSE(device.renderer.Render(1, inputs).IsSubmitted()); // Only the requested result is stale.
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events.back(), RenderEvent::eDiscarded);
    EXPECT_EQ(device.rhi->submissionAttempts, 1u);
}
} // namespace
} // namespace zen::rc
