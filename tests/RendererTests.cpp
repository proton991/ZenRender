#include "ZenRender/Renderer/Renderer.h"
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
                                   {{"Taps", 2u}},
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
    broken                           = pipeline;
    broken.steps[1].inputs[0].source = {"A", "Result"};
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    EXPECT_NE(device.renderer.GetError().find("cycle"), std::string::npos);
    broken                           = pipeline;
    broken.steps[1].inputs[0].source = {"Mask", "Bits"};
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
    broken                              = pipeline;
    broken.steps[0].parameters[0].value = 4.5f;
    EXPECT_FALSE(device.renderer.Configure(broken, registry, caps));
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
            m_last                        = resources.CreateVersion(previous);
            if (!request->omitWriter)
            {
                build.Graph()
                    .AddTransferPass("Copy")
                    .SetInstanceLabel(build.Instance())
                    .CopyBuffer(source, m_last, {0, 0, m_bytes});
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
    ASSERT_TRUE(device.renderer.RemoveView(17));
    ASSERT_TRUE(device.renderer.AddView(17));
    request.staleOutput = false;
    EXPECT_TRUE(device.renderer.Render(17, inputs).IsSubmitted()) << device.renderer.GetError();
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
