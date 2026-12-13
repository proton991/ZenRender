#include "ZenRender/Renderer/Renderer.h"
#include "ZenRender/RDG/RDGDebugSnapshot.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>

namespace zen::rc
{
namespace
{
using Image                  = RHIResourcePtr<RHITexture>;
constexpr DataFormat kFormat = DataFormat::eR8G8B8A8UNORM;
constexpr uint64_t   kLeft   = 17;
constexpr uint64_t   kRight  = 42;

class ProduceColor final : public RenderFeature
{
public:
    bool Build(RenderBuild& build) override
    {
        const Image* target = build.Input<Image>("target");
        bool         valid  = target && *target;
        if (valid)
        {
            RDGTextureDesc desc{};
            desc.name             = "Offscreen";
            desc.texFormat.format = kFormat;
            desc.texFormat.width  = (*target)->GetWidth();
            desc.texFormat.height = (*target)->GetHeight();
            desc.texFormat.depth  = 1;
            desc.usageFlags.SetFlags(RHITextureUsageFlagBits::eTransferDst, RHITextureUsageFlagBits::eSampled,
                                     RHITextureUsageFlagBits::eTransferSrc);
            RDGResourceManager& resources = *build.Graph().GetResourceManager();
            const RDGTexture    color     = resources.CreateVersion(resources.CreateTexture(desc));
            build.Graph().AddTransferPass(build.Instance()).ClearTexture(color, {});
            valid = build.Output("color", color);
        }
        return valid;
    }
};

class PresentColor final : public RenderFeature
{
public:
    bool Build(RenderBuild& build) override
    {
        const Image*     target = build.Input<Image>("target");
        const RDGTexture source = build.Texture("source");
        bool             valid  = target && *target && source;
        if (valid)
        {
            RDGResourceManager&  resources = *build.Graph().GetResourceManager();
            const RDGTexture     imported  = resources.ImportTexture(target->Get(), RDGImportContents::eUndefined);
            const RDGTexture     result    = resources.CreateVersion(imported);
            RHITextureCopyRegion region{};
            region.size = {(*target)->GetWidth(), (*target)->GetHeight(), 1};
            region.srcSubresources.aspect.SetFlag(RHITextureAspectFlagBits::eColor);
            region.dstSubresources.aspect.SetFlag(RHITextureAspectFlagBits::eColor);
            build.Graph().AddTransferPass(build.Instance()).CopyTexture(source, result, MakeVecView(&region, 1));
            valid = build.Output("presented", result);
        }
        return valid;
    }
};

struct FilterDevice
{
    RHICommandListExecutor&                      executor;
    RHIResourcePtr<RHIShader>                    shader;
    RHIResourcePtr<RHISampler>                   sampler;
    HeapVector<std::pair<uint64_t, RenderEvent>> events;
    test::fake::RHISubmissionGate*               releaseOnAllocation{nullptr};

    Image CreateHistory(const TextureFormat& extent)
    {
        // Texture creation invokes the RHI thread. Release it once the second build has selected its history.
        if (releaseOnAllocation)
        {
            std::exchange(releaseOnAllocation, nullptr)->Open();
        }
        RHITextureCreateInfo info{};
        info.type   = RHITextureType::e2D;
        info.format = kFormat;
        info.width  = extent.width;
        info.height = extent.height;
        info.usageFlags.SetFlags(RHITextureUsageFlagBits::eStorage, RHITextureUsageFlagBits::eSampled,
                                 RHITextureUsageFlagBits::eTransferSrc);
        return Image::Adopt(executor.CreateTexture(info));
    }
};

class TemporalFilter final : public RenderFeature
{
public:
    explicit TemporalFilter(FilterDevice& device) : m_device(device) {}

    bool Build(RenderBuild& build) override
    {
        RDGResourceManager& resources = *build.Graph().GetResourceManager();
        const RDGTexture    source    = build.Texture("source");
        RDGTextureDesc      desc;
        const size_t        latest   = m_slots[0].frame >= m_slots[1].frame ? 0 : 1;
        const Slot&         previous = m_slots[latest];
        Slot&               next     = m_slots[1 - latest];
        // Preserve the accepted fallback while a newer frame is still provisional.
        bool valid = !next.pending && !(previous.pending && next.frame) && source && resources.GetTextureDesc(source, desc);
        const TextureFormat& extent = desc.texFormat;
        RDGTexture           history;
        if (valid && previous.frame && previous.Matches(extent))
        {
            history = resources.ImportTexture(previous.image.Get());
            valid   = bool(history);
        }
        if (valid && !next.Matches(extent))
        {
            next.image = m_device.CreateHistory(extent);
            valid      = bool(next.image);
        }
        if (valid)
        {
            const RDGTexture   imported = resources.ImportTexture(next.image.Get(), RDGImportContents::eUndefined);
            const RDGTexture   written  = resources.CreateVersion(imported);
            RDGComputePassDesc pass;
            pass.SetShader(m_device.shader.Get());
            pass.SetPassTag(build.Instance());
            pass.instanceLabel = "history";
            pass.allowCulling  = true;
            pass.BindSampledTexture("texture", m_device.sampler.Get(), source);
            if (history)
            {
                pass.BindSampledTexture("uTextureArray", m_device.sampler.Get(), history);
            }
            pass.BindStorageImage("write_image", written, RDGContentGuarantee::eFullWrite);
            build.Graph().AddComputePass(std::move(pass)).RecordPassCommands([extent](RDGPassCmdEncoder& encoder) {
                encoder.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            });
            valid = build.Output("filtered", written) && build.TrackHistory(written);
            if (valid)
            {
                next.frame   = build.Frame();
                next.pending = true;
            }
        }
        return valid;
    }

    void OnSubmission(uint64_t frame, RenderEvent event) override
    {
        m_device.events.emplace_back(frame, event);
        Slot& slot = m_slots[0].frame == frame ? m_slots[0] : m_slots[1];
        ASSERT_EQ(slot.frame, frame);
        ASSERT_TRUE(slot.pending);
        slot.pending = event == RenderEvent::eQueued;
        if (event == RenderEvent::eDiscarded || event == RenderEvent::eRejected)
        {
            slot.frame = 0;
        }
    }

private:
    // Each view owns two images. The test host waits for GPU completion before either slot is reused.
    struct Slot
    {
        Image    image;
        uint64_t frame{0};
        bool     pending{false};

        bool Matches(const TextureFormat& extent) const
        {
            return image && image->GetWidth() == extent.width && image->GetHeight() == extent.height;
        }
    };
    FilterDevice& m_device;
    Slot          m_slots[2];
};

struct Exercise
{
    test::fake::DestructionLog destroyed;
    test::fake::TestRHI*       backend = ZEN_NEW() test::fake::TestRHI(destroyed);
    RHICommandListExecutor     executor;
    RDGContext                 context;
    FilterDevice               filter{executor};
    RenderPipeline             pipeline;
    Renderer                   renderer{context};

    explicit Exercise(RHIExecutionMode mode) : executor(CreateBackend(), mode), context(executor) {}

    test::fake::TestRHI* CreateBackend()
    {
        backend->submissionQueueCapabilities = test::fake::DistinctComputeQueues();
        return backend;
    }

    Image Target(uint32_t width = 8)
    {
        RHITextureCreateInfo info{};
        info.type   = RHITextureType::e2D;
        info.format = kFormat;
        info.width  = width;
        info.height = 8;
        info.usageFlags.SetFlag(RHITextureUsageFlagBits::eTransferDst);
        return Image::Adopt(executor.CreateTexture(info));
    }

    bool Configure()
    {
        RHIShaderCreateInfo info;
        info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
        const uint8_t module[]{1, 2, 3, 4};
        info.spirv->AppendStageSPIRV(RHIShaderStage::eCompute, module);
        filter.shader  = RHIResourcePtr<RHIShader>::Adopt(executor.CreateShader(info));
        filter.sampler = RHIResourcePtr<RHISampler>::Adopt(executor.CreateSampler({}));
        if (filter.shader)
        {
            static_cast<test::fake::TestShader*>(filter.shader.Get())->SetDescriptorArray("uTextureArray", 1);
        }

        RenderFeatureRegistry& registry = pipeline.registry;
        const RenderPort       target   = RenderPort::Host<Image>("target");
        const RenderPort       source   = RenderPort::Texture("source", kFormat);
        const bool             registered =
            registry.Register({"Produce",
                               {target},
                               {RenderPort::Texture("color", kFormat)},
                               {},
                               {},
                               [](std::span<const RenderParameter>) { return MakeUnique<ProduceColor>(); },
                               false,
                               "Offscreen.v1"})
            && registry.Register({"Temporal",
                                  {source},
                                  {RenderPort::Texture("filtered", kFormat)},
                                  {},
                                  {},
                                  [this](std::span<const RenderParameter>) { return MakeUnique<TemporalFilter>(filter); },
                                  false,
                                  "Filter.v1"})
            && registry.Register({"Present",
                                  {source, target},
                                  {RenderPort::Texture("presented", kFormat)},
                                  {},
                                  {},
                                  [](std::span<const RenderParameter>) { return MakeUnique<PresentColor>(); }});
        const RenderConnection output{"target", {{}, "target"}};
        const RenderSource     color{"produce", "color"};
        pipeline.inputs  = {target, RenderPort::Host<bool>("enabled")};
        pipeline.steps   = {{"produce", "Produce", {output}},
                            {"temporal", "Temporal", {{"source", color}}, {}, "enabled", {{"filtered", color}}},
                            {"present", "Present", {{"source", {"temporal", "filtered"}}, output}}};
        pipeline.results = {{"present", "presented"}};
        return registered && filter.shader && filter.sampler && renderer.Configure(pipeline) && renderer.AddView(kLeft)
            && renderer.AddView(kRight);
    }

    RDGSubmission Render(uint64_t view, const Image& target, bool enabled = true, RDGDebugSnapshot* capture = nullptr)
    {
        const RenderInput inputs[]{RenderInput::Bind("target", target), RenderInput::Bind("enabled", enabled)};
        return renderer.Render(view, inputs, nullptr, {.capture = capture});
    }

    RDGSubmission QueueBehindGate(const Image& target, test::fake::RHISubmissionGate& gate, bool reject)
    {
        executor.FlushRHIThread();
        backend->failSubmissionAt = reject ? 1 : 0;
        backend->beforeSubmission = std::bind_front(&test::fake::RHISubmissionGate::OnSubmission, &gate);
        const RDGSubmission first = Render(kLeft, target);
        EXPECT_TRUE(first.IsQueued()) << renderer.GetError();
        EXPECT_EQ(gate.entered.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(renderer.Poll());
        EXPECT_FALSE(renderer.RemoveView(kLeft));
        EXPECT_FALSE(renderer.Configure(pipeline));
        EXPECT_NE(renderer.GetError().find("unconfirmed history"), std::string::npos);
        EXPECT_EQ(filter.events.size(), 1u);
        return first;
    }
};

bool HasProducerEdge(const RDGDebugSnapshot& snapshot, const RDGDebugPass& producer, const RDGDebugPass& consumer)
{
    return std::any_of(snapshot.dependencies.begin(), snapshot.dependencies.end(), [&](const RDGDependency& edge) {
        return edge.reason == RDGDependencyReason::eVersionProducer && int32_t(edge.source) == producer.id
            && int32_t(edge.destination) == consumer.id;
    });
}

TEST(RendererExercise, TwoViewsKeepSeparateHistoriesAcrossResizeDeclineAndBypass)
{
    Exercise scene(RHIExecutionMode::eInline);
    ASSERT_TRUE(scene.Configure()) << scene.renderer.GetError();
    const Image left    = scene.Target();
    const Image right   = scene.Target();
    const Image resized = scene.Target(16);
    ASSERT_TRUE(left && right && resized);
    test::fake::TestContext& graphics = scene.backend->graphics;
    RDGDebugSnapshot         snapshot;
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kLeft, left, true, &snapshot))) << scene.renderer.GetError();
    ASSERT_EQ(snapshot.passes.size(), 3u);
    EXPECT_EQ(snapshot.passes[0].name, "produce");
    EXPECT_EQ(snapshot.passes[1].name, "temporal");
    EXPECT_EQ(snapshot.passes[1].instanceLabel, "history");
    EXPECT_EQ(snapshot.passes[1].featureInstance, "temporal");
    EXPECT_EQ(snapshot.passes[1].view, kLeft);
    EXPECT_EQ(snapshot.passes[2].name, "present");
    EXPECT_TRUE(HasProducerEdge(snapshot, snapshot.passes[0], snapshot.passes[1]));
    EXPECT_TRUE(HasProducerEdge(snapshot, snapshot.passes[1], snapshot.passes[2]));
    ASSERT_EQ(graphics.imageCopyTextures.size(), 1u);
    const Image leftHistory(graphics.imageCopyTextures.back().first);
    EXPECT_EQ(graphics.imageCopyTextures.back().second, left.Get());
    ASSERT_EQ(graphics.boundResources.size(), 2u);
    EXPECT_EQ(graphics.boundResources.back(), leftHistory->GetDefaultView());

    graphics.boundResources.clear();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kRight, right))) << scene.renderer.GetError();
    ASSERT_EQ(graphics.boundResources.size(), 2u);
    const Image rightHistory(graphics.imageCopyTextures.back().first);
    EXPECT_NE(leftHistory.Get(), rightHistory.Get());
    EXPECT_EQ(graphics.imageCopyTextures.back().second, right.Get());

    // A change downstream and a reordered host layout leave the two keyed histories intact.
    RenderPipeline edited = scene.pipeline;
    std::swap(edited.inputs[0], edited.inputs[1]);
    edited.steps[2].name       = "display";
    edited.results[0].instance = "display";
    ASSERT_TRUE(scene.renderer.Configure(edited)) << scene.renderer.GetError();

    bool              enabled = true;
    const RenderInput inputs[]{RenderInput::Bind("target", left), RenderInput::Bind("enabled", enabled)};
    ASSERT_TRUE(scene.renderer.Prepare(kLeft, inputs)) << scene.renderer.GetError();
    ASSERT_FALSE(scene.filter.events.empty());
    EXPECT_EQ(scene.filter.events.back().second, RenderEvent::eDiscarded);
    scene.backend->failSubmissionAt = scene.backend->submissionAttempts + 1;
    EXPECT_EQ(scene.Render(kLeft, left).GetStatus(), RDGSubmissionStatus::eDeclined);
    EXPECT_EQ(scene.filter.events.back().second, RenderEvent::eRejected);
    graphics.boundResources.clear();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kLeft, left))) << scene.renderer.GetError();
    ASSERT_EQ(graphics.boundResources.size(), 3u);
    EXPECT_EQ(graphics.boundResources[1], leftHistory->GetDefaultView());

    graphics.boundResources.clear();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kLeft, resized))) << scene.renderer.GetError();
    ASSERT_EQ(graphics.boundResources.size(), 2u);
    EXPECT_EQ(graphics.imageCopyTextures.back().second, resized.Get());
    EXPECT_EQ(graphics.imageCopies.back().size.x, resized->GetWidth());

    const size_t eventCount = scene.filter.events.size();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kRight, right, false, &snapshot))) << scene.renderer.GetError();
    EXPECT_EQ(scene.filter.events.size(), eventCount);
    ASSERT_EQ(snapshot.passes.size(), 2u);
    EXPECT_TRUE(HasProducerEdge(snapshot, snapshot.passes[0], snapshot.passes[1]));
    test::fake::TestContext& bypass = snapshot.mode == RDGDebugExecutionMode::Transfer ? scene.backend->transfer : graphics;
    ASSERT_FALSE(bypass.textureClears.empty());
    ASSERT_FALSE(bypass.imageCopyTextures.empty());
    EXPECT_EQ(bypass.imageCopyTextures.back().first, bypass.textureClears.back().texture);
    EXPECT_EQ(bypass.imageCopyTextures.back().second, right.Get());
    graphics.boundResources.clear();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kRight, right))) << scene.renderer.GetError();
    ASSERT_EQ(graphics.boundResources.size(), 3u);
    EXPECT_EQ(graphics.boundResources[1], rightHistory->GetDefaultView());

    // The callback's C++ type is unchanged, but the producer changed its content contract.
    edited.registry = {};
    for (const RenderFeatureType& type : scene.pipeline.registry.Types())
    {
        RenderFeatureType replacement = type;
        if (type.name == "Produce")
        {
            replacement.historyKey = "Offscreen.v2";
        }
        ASSERT_TRUE(edited.registry.Register(std::move(replacement)));
    }
    ASSERT_TRUE(scene.renderer.Configure(edited));
    graphics.boundResources.clear();
    ASSERT_TRUE(scene.context.WaitForCompletion(scene.Render(kRight, right)));
    EXPECT_EQ(graphics.boundResources.size(), 2u);
}

TEST(RendererExercise, ThreadedBuildReadsProvisionalHistoryBeforeOrderedConfirmation)
{
    test::fake::RHISubmissionGate gate;
    Exercise                      scene(RHIExecutionMode::eThreaded);
    ASSERT_TRUE(scene.Configure()) << scene.renderer.GetError();
    const Image target = scene.Target();
    ASSERT_TRUE(target);
    scene.QueueBehindGate(target, gate, false);
    scene.filter.releaseOnAllocation = &gate;
    const RDGSubmission second       = scene.Render(kLeft, target);
    gate.Open();
    ASSERT_TRUE(second.IsQueued()) << scene.renderer.GetError();
    ASSERT_TRUE(scene.renderer.Poll(true)) << scene.renderer.GetError();
    EXPECT_TRUE(gate.releasedInTime);
    const std::pair<uint64_t, RenderEvent> expected[]{
        {1, RenderEvent::eQueued}, {2, RenderEvent::eQueued}, {1, RenderEvent::eAccepted}, {2, RenderEvent::eAccepted}};
    ASSERT_EQ(scene.filter.events.size(), std::size(expected));
    for (size_t i = 0; i < std::size(expected); ++i)
    {
        EXPECT_EQ(scene.filter.events[i], expected[i]);
    }
    ASSERT_TRUE(scene.context.WaitForCompletion(second));
    const test::fake::TestContext& graphics = scene.backend->graphics;
    ASSERT_EQ(graphics.imageCopyTextures.size(), 2u);
    ASSERT_EQ(graphics.boundResources.size(), 5u);
    EXPECT_EQ(graphics.boundResources[3], graphics.imageCopyTextures[0].first->GetDefaultView());
    EXPECT_NE(graphics.imageCopyTextures[0].first, graphics.imageCopyTextures[1].first);
    EXPECT_TRUE(scene.renderer.RemoveView(kLeft));
}

TEST(RendererExercise, LateNativeRejectionLeavesNoAcceptedHistory)
{
    test::fake::RHISubmissionGate gate;
    Exercise                      scene(RHIExecutionMode::eThreaded);
    ASSERT_TRUE(scene.Configure()) << scene.renderer.GetError();
    const Image target = scene.Target();
    ASSERT_TRUE(target);
    const RDGSubmission first = scene.QueueBehindGate(target, gate, true);
    gate.Open();
    ASSERT_TRUE(first.IsQueued());
    EXPECT_EQ(first.Wait().submission, RHISubmissionResult::eRejected);
    EXPECT_TRUE(gate.releasedInTime);
    EXPECT_FALSE(scene.renderer.Poll(true));
    ASSERT_EQ(scene.filter.events.size(), 2u);
    EXPECT_EQ(scene.filter.events[0].second, RenderEvent::eQueued);
    EXPECT_EQ(scene.filter.events[1].second, RenderEvent::eRejected);
    EXPECT_EQ(scene.filter.events[1].first, scene.filter.events[0].first);
    EXPECT_TRUE(scene.backend->graphics.imageCopyTextures.empty());
    EXPECT_TRUE(scene.renderer.RemoveView(kLeft));
}
} // namespace
} // namespace zen::rc
