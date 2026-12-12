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
};

class CopyFeature final : public RenderFeature
{
public:
    CopyFeature(uint32_t bytes, HeapVector<RenderEvent>& events) : m_bytes(bytes), m_events(events) {}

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
            m_last = resources.CreateVersion(resources.ImportBuffer(request->destination, RDGImportContents::eUndefined));
            if (!request->omitWriter)
            {
                build.Graph()
                    .AddTransferPass("Copy")
                    .SetInstanceLabel(build.Instance())
                    .CopyBuffer(source, m_last, {0, 0, m_bytes});
            }
            valid = build.TrackHistory(m_last) && build.Output("Copy", m_last);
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
    RDGBuffer                m_last; // Intentionally stale for the negative test.
};

TEST(RenderPipeline, BindingAndProducerFailuresDoNotSubmitOrPublishHistory)
{
    HeapVector<RenderEvent> events;
    RendererDevice          device;
    RenderFeatureType       type;
    type.name     = "Transfer";
    type.inputs   = {RenderPort::Host<CopyRequest>("Request")};
    type.outputs  = {RenderPort::Buffer("Copy")};
    type.defaults = {{"Bytes", 512u}};
    type.create   = [&events](std::span<const RenderParameter> parameters) {
        return MakeUnique<CopyFeature>(*std::get_if<uint32_t>(&parameters[0].value), events);
    };
    RenderFeatureRegistry registry;
    ASSERT_TRUE(registry.Register(std::move(type)));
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
} // namespace
} // namespace zen::rc
