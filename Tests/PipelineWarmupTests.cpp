#include "Pipeline/PipelineCache.h"
#include "ZenRender/Pipeline/PipelineBatch.h"
#include "ZenRHI/TestSupport/FakeRHI.h"
#include <gtest/gtest.h>
#include <limits>

namespace zen::rc
{
struct PipelineCacheTestAccess
{
    using KeyType = PipelineCache::PipelineKey;
    static KeyType Key(RHIShader*                                             shader,
                       const RHIGfxPipelineStates&                            states,
                       const RHIRenderingLayout&                              layout,
                       const HashMap<uint32_t, RHIShaderSpecializationValue>& constants = {})
    {
        return PipelineCache::MakePipelineKey(shader, &states, &layout, constants);
    }
    static void CheckCollisions(RHIShader* shader, const RHIRenderingLayout& layout)
    {
        RHIGfxPipelineStates states;
        KeyType              first          = Key(shader, states, layout);
        states.rasterizationState.lineWidth = 2;
        KeyType second                      = Key(shader, states, layout);
        ASSERT_FALSE(first == second);
        // Force identical hashes while using the production key equality and LRU container.
        first.hash = second.hash = 0;
        LRUCache<KeyType, int, PipelineCache::PipelineKeyHasher> cache(2);
        cache.try_emplace(first, 11);
        cache.try_emplace(second, 29);
        ASSERT_EQ(cache.size(), 2u);
        EXPECT_EQ(cache.find(first)->second, 11);
        EXPECT_EQ(cache.find(second)->second, 29);
    }

    // Bypass the live eligibility check to simulate an invalid record with a correct checksum.
    static void AppendUncheckedGraphics(PipelineCache&              cache,
                                        RHIShader*                  shader,
                                        const RHIGfxPipelineStates& states,
                                        const RHIRenderingLayout&   layout)
    {
        cache.Collect(Key(shader, states, layout), *shader);
    }
};

namespace
{
struct Device
{
    test::fake::DestructionLog              destroyed;
    test::fake::TestRHI                     rhi{destroyed};
    HeapVector<RHIResourcePtr<RHIPipeline>> deferred;
    PipelineCache cache{rhi,
                        [this](RHIPipeline* pipeline) { deferred.push_back(RHIResourcePtr<RHIPipeline>::Adopt(pipeline)); }};

    RHIResourcePtr<RHIShader> Shader(const char*                           name,
                                     std::initializer_list<RHIShaderStage> stages,
                                     uint8_t                               code           = 1,
                                     uint32_t                              specialization = 0)
    {
        RHIShaderCreateInfo info;
        info.name  = name;
        info.spirv = MakeRefCountPtr<RHIShaderGroupSPIRV>();
        for (RHIShaderStage stage : stages)
        {
            const uint8_t module[]{code, uint8_t(stage), 2, 3};
            info.spirv->AppendStageSPIRV(stage, module);
        }
        info.SetSpecialization(12, specialization);
        // The fake backend uses its own reflection for these synthetic modules,
        // including when the cache creates a specialized shader from the base.
        rhi.reflectedShaderInfos[info.name] = info;
        return RHIResourcePtr<RHIShader>::Adopt(rhi.CreateShader(info));
    }
};

struct Workload
{
    RHIResourcePtr<RHIShader>       graphics;
    RHIResourcePtr<RHIShader>       compute;
    RHIResourcePtr<RHIShader>       rays;
    RHIGfxPipelineStates            states;
    RHIRenderingLayout              layout;
    RHIRayTracingPipelineCreateInfo tracing;

    explicit Workload(Device& device) :
        graphics(device.Shader("graphics", {RHIShaderStage::eVertex, RHIShaderStage::eFragment})),
        compute(device.Shader("compute", {RHIShaderStage::eCompute})),
        rays(device.Shader("rays", {RHIShaderStage::eRayGeneration, RHIShaderStage::eMiss, RHIShaderStage::eClosestHit}))
    {
        states.colorBlendState.AddAttachment();
        states.colorBlendState.blendConstants.g    = 0.5f;
        states.depthStencilState.enableDepthWrite  = true;
        states.depthStencilState.backOp.reference  = 13;
        states.multiSampleState.sampleMasks       ^= uint64_t(1) << 36;
        states.dynamicStates.Enable(RHIDynamicState::eViewport, RHIDynamicState::eScissor);
        layout.SetRenderArea(3, 5, 640, 360);
        layout.numColorRenderTargets           = 1;
        layout.colorRenderTargets[0].format    = DataFormat::eR16G16B16A16SFloat;
        layout.hasDepthStencilRT               = true;
        layout.depthStencilRenderTarget.format = DataFormat::eD32SFloat;
        tracing.pShader                        = rays.Get();
        tracing.groups                         = {{RHIRayTracingShaderGroupType::eRayGeneration, 0},
                                                  {RHIRayTracingShaderGroupType::eMiss, 1},
                                                  {RHIRayTracingShaderGroupType::eHit, kUnusedRayTracingShader, 2}};
        tracing.maxRecursionDepth              = 2;
        RHIRayTracingCapabilities& rt          = device.rhi.info.rayTracing;
        rt.pipeline                            = true;
        rt.shaderGroupBaseAlignment            = 64;
        rt.shaderGroupHandleAlignment          = 32;
        rt.shaderGroupHandleSize               = 32;
        rt.maxShaderGroupStride                = 4096;
        rt.maxRayRecursionDepth                = 2;
        rt.maxRayDispatchInvocationCount       = 65536;
    }
};

TEST(PipelineCache, PipelineKeysCompareDescriptorsAndSurviveHashCollisions)
{
    using Access = PipelineCacheTestAccess;

    Device             device;
    Workload           work(device);
    RHIShader*         shader = work.graphics.Get();
    RHIRenderingLayout layout = work.layout;
    layout.hasDepthStencilRT  = false;
    RHIGfxPipelineStates base;
    base.colorBlendState.AddAttachment();

    const PipelineCacheTestAccess::KeyType key = Access::Key(shader, base, layout);

    std::array<RHIGfxPipelineStates, 12> changes;

    changes.fill(base);
    changes[0].primitiveType                                       = RHIDrawPrimitiveType::eLineList;
    changes[1].rasterizationState.lineWidth                        = 2;
    changes[2].rasterizationState.depthBiasClamp                   = 0.25f;
    changes[3].multiSampleState.sampleCount                        = SampleCount::e4;
    changes[4].multiSampleState.sampleMasks                       ^= 4;
    changes[5].depthStencilState.enableDepthWrite                  = true;
    changes[6].depthStencilState.frontOp.reference                 = 7;
    changes[7].depthStencilState.backOp.writeMask                  = 0x80000000;
    changes[8].colorBlendState.attachments[0].srcColorBlendFactor  = RHIBlendFactor::eOne;
    changes[9].colorBlendState.attachments[0].srcAlphaBlendFactor  = RHIBlendFactor::eOne;
    changes[10].colorBlendState.blendConstants.r                   = 0.25f;
    changes[11].dynamicStates.Enable(RHIDynamicState::eLineWidth);

    for (size_t i = 0; i < changes.size(); ++i)
    {
        SCOPED_TRACE(i);

        EXPECT_FALSE(key == Access::Key(shader, changes[i], layout));
    }

    Access::CheckCollisions(shader, layout);

    RHIRenderingLayout other            = layout;
    other.colorRenderTargets[0].loadOp  = RHIRenderTargetLoadOp::eLoad;
    other.colorRenderTargets[0].storeOp = RHIRenderTargetStoreOp::eNone;
    EXPECT_TRUE(key == Access::Key(shader, base, other));

    // Either static state bakes the rectangle. A fully dynamic pipeline ignores it.
    other.SetRenderArea(7, 11, 320, 180);
    EXPECT_NE(key, Access::Key(shader, base, other));
    for (RHIDynamicState dynamic : {RHIDynamicState::eViewport, RHIDynamicState::eScissor})
    {
        RHIGfxPipelineStates mixed = base;
        mixed.dynamicStates.Enable(dynamic);
        EXPECT_NE(Access::Key(shader, mixed, layout), Access::Key(shader, mixed, other));
    }
    EXPECT_EQ(Access::Key(shader, work.states, layout), Access::Key(shader, work.states, other));

    other                                  = layout;
    other.colorRenderTargets[0].numSamples = SampleCount::e4;
    EXPECT_FALSE(key == Access::Key(shader, base, other));
    other                   = layout;
    other.hasDepthStencilRT = true;
    EXPECT_FALSE(key == Access::Key(shader, base, other));
    layout                                    = other;
    other.depthStencilRenderTarget.numSamples = SampleCount::e4;
    EXPECT_FALSE(Access::Key(shader, base, layout) == Access::Key(shader, base, other));

    // A 64-sample pipeline must retain mask bits above the first Vulkan mask word.
    RHIGfxPipelineStates fullMask             = base;

    fullMask.multiSampleState.sampleCount     = SampleCount::e64;

    RHIGfxPipelineStates partialMask          = fullMask;

    partialMask.multiSampleState.sampleMasks ^= uint64_t{1} << 40;

    EXPECT_FALSE(Access::Key(shader, fullMask, layout) == Access::Key(shader, partialMask, layout));

    // Bitwise float identity remains reflexive, including unusual payloads.
    base.rasterizationState.lineWidth = std::numeric_limits<float>::quiet_NaN();

    EXPECT_TRUE(Access::Key(shader, base, layout) == Access::Key(shader, base, layout));
}

TEST(PipelineWarmup, ReusesAllKindsOnFreshDeviceAndReexportsIdenticalDescriptions)
{
    constexpr uint64_t  configuration = 0x12345678abcdef01ull;
    HeapVector<uint8_t> bytes;
    uint64_t            firstId = 0;
    {
        Device   source;
        Workload work(source);
        work.states.dynamicStates = {};
        firstId                   = work.compute->GetStableId();
        ASSERT_NE(source.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
        source.cache.SetPipelineWarmupCollection(true, configuration);
        ASSERT_NE(source.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
        ASSERT_NE(source.cache.GetOrCreateGfxPipeline(work.states, work.graphics.Get(), &work.layout, {{13, 1.25f}, {5, true}},
                                                      false),
                  nullptr);
        ASSERT_NE(source.cache.GetOrCreateRayTracingPipeline(work.tracing, false), nullptr);
        const RHIResourcePtr<RHIShader> replacement = source.Shader("renamed", {RHIShaderStage::eCompute});
        ASSERT_NE(source.cache.GetOrCreateComputePipeline(replacement.Get(), false), nullptr);
        source.cache.SetPipelineWarmupCollection(false);
        ASSERT_EQ(source.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eSuccess);
    }

    Device   target;
    Workload work(target);
    work.states.dynamicStates = {};
    RHIShader* shaders[]{work.rays.Get(), work.graphics.Get(), work.compute.Get()};
    ASSERT_NE(work.compute->GetStableId(), firstId);
    PipelineBatch              batch;
    const PipelineWarmupResult scheduled = target.cache.ImportPipelineWarmup(bytes, shaders, configuration, &batch);
    EXPECT_EQ(scheduled.resolved, 1u);
    EXPECT_EQ(scheduled.unsupported, 2u);
    EXPECT_TRUE(target.rhi.createdPipelines.empty());
    target.cache.SetPipelineWarmupCollection(true, configuration);
    const PipelineWarmupResult result = target.cache.ImportPipelineWarmup(bytes, shaders, configuration);
    ASSERT_EQ(result.status, PipelineWarmupStatus::eSuccess);
    ASSERT_EQ(result.warmed, 3u);
    ASSERT_EQ(target.rhi.createdPipelines.size(), 3u);
    EXPECT_EQ(target.cache.GetOrCreateComputePipeline(work.compute.Get(), false), target.rhi.createdPipelines[0]);
    EXPECT_EQ(
        target.cache.GetOrCreateGfxPipeline(work.states, work.graphics.Get(), &work.layout, {{5, true}, {13, 1.25f}}, false),
        target.rhi.createdPipelines[1]);
    EXPECT_EQ(target.cache.GetOrCreateRayTracingPipeline(work.tracing, false), target.rhi.createdPipelines[2]);
    EXPECT_EQ(target.rhi.pipelineCount, 3u);
    HeapVector<uint8_t> reexported;
    ASSERT_EQ(target.cache.ExportPipelineWarmup(reexported), PipelineWarmupStatus::eSuccess);
    EXPECT_TRUE(std::ranges::equal(reexported, bytes));
    RHIPipeline* original = target.rhi.createdPipelines[1];
    work.layout.SetRenderArea(3, 5, 1280, 720);
    RHIPipeline* resized =
        target.cache.GetOrCreateGfxPipeline(work.states, work.graphics.Get(), &work.layout, {{5, true}, {13, 1.25f}}, false);
    ASSERT_NE(resized, nullptr);
    EXPECT_NE(resized, original);
}

TEST(PipelineWarmup, EmptyStaticAreaIsNotCollectedAndInvalidExtentsRejectTheWholeImport)
{
    Device   source;
    Workload work(source);
    source.cache.SetPipelineWarmupCollection(true);
    ASSERT_NE(source.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
    work.states.dynamicStates = {};
    work.layout.renderArea    = {};
    // The fake device accepts an empty static layout. It must not poison valid recipes.
    ASSERT_NE(source.cache.GetOrCreateGfxPipeline(work.states, work.graphics.Get(), &work.layout, {}, false), nullptr);
    HeapVector<uint8_t> bytes;
    ASSERT_EQ(source.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eSuccess);
    Device     target;
    Workload   available(target);
    RHIShader* shaders[]{available.compute.Get(), available.graphics.Get()};
    ASSERT_EQ(target.cache.ImportPipelineWarmup(bytes, shaders).warmed, 1u);

    // Only the viewport is static, so a negative origin alone is not a reason to reject.
    work.states.dynamicStates.Enable(RHIDynamicState::eScissor);
    for (const Rect2<int>& area : {Rect2<int>(0, 16), Rect2<int>(INT32_MIN, INT32_MAX, 0, 16)})
    {
        source.cache.SetPipelineWarmupCollection(true);
        ASSERT_NE(source.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
        work.layout.renderArea = area;
        PipelineCacheTestAccess::AppendUncheckedGraphics(source.cache, work.graphics.Get(), work.states, work.layout);
        ASSERT_EQ(source.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eSuccess);
        target.cache.Invalidate();
        EXPECT_EQ(target.cache.ImportPipelineWarmup(bytes, shaders).status, PipelineWarmupStatus::eInvalidData);
        EXPECT_EQ(target.rhi.pipelineCount, 1u);
    }
}

TEST(PipelineWarmup, RejectsMalformedOrStaleInputBeforeCreationAndSkipsUnavailableShaders)
{
    Device   source;
    Workload work(source);
    source.cache.SetPipelineWarmupCollection(true, 7);
    ASSERT_NE(source.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
    ASSERT_NE(source.cache.GetOrCreateRayTracingPipeline(work.tracing, false), nullptr);
    HeapVector<uint8_t> bytes;
    ASSERT_EQ(source.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eSuccess);

    Device     target;
    Workload   available(target);
    RHIShader* shaders[]{available.compute.Get(), available.rays.Get()};
    EXPECT_EQ(target.cache.ImportPipelineWarmup(bytes, shaders, 8).status, PipelineWarmupStatus::eIncompatibleConfiguration);
    EXPECT_EQ(target.cache.ImportPipelineWarmup({bytes.data(), bytes.size() - 1}, shaders, 7).status,
              PipelineWarmupStatus::eInvalidData);
    HeapVector<uint8_t> corrupt  = bytes;
    corrupt.back()              ^= 1;
    EXPECT_EQ(target.cache.ImportPipelineWarmup(corrupt, shaders, 7).status, PipelineWarmupStatus::eInvalidData);
    corrupt    = bytes;
    corrupt[4] = 1; // Version 1 omitted the static viewport and scissor rectangle.
    EXPECT_EQ(target.cache.ImportPipelineWarmup(corrupt, shaders, 7).status, PipelineWarmupStatus::eUnsupportedVersion);
    corrupt.resize(kMaxPipelineWarmupBytes + 1);
    EXPECT_EQ(target.cache.ImportPipelineWarmup(corrupt, shaders, 7).status, PipelineWarmupStatus::eLimitExceeded);

    const RHIResourcePtr<RHIShader> changed     = target.Shader("compute", {RHIShaderStage::eCompute}, 2);
    const RHIResourcePtr<RHIShader> specialized = target.Shader("other", {RHIShaderStage::eCompute}, 1, 9);
    RHIShader* unavailable[]{work.compute.Get(), nullptr, changed.Get(), specialized.Get(), available.rays.Get()};
    target.rhi.info.rayTracing.maxRayRecursionDepth = 1;
    const PipelineWarmupResult skipped              = target.cache.ImportPipelineWarmup(bytes, unavailable, 7);
    EXPECT_EQ(skipped.missingShaders, 1u);
    EXPECT_EQ(skipped.unsupported, 1u);
    EXPECT_EQ(target.cache.GetOrCreateComputePipeline(work.compute.Get(), false), nullptr);
    EXPECT_EQ(target.rhi.pipelineCount, 0u);

    target.cache.SetPipelineWarmupCollection(true, 7);
    for (uint32_t attempt = 1; attempt <= 2; ++attempt)
    {
        target.rhi.failPipelineCreationAt = attempt;
        const PipelineWarmupResult failed = target.cache.ImportPipelineWarmup(bytes, shaders, 7);
        EXPECT_EQ(failed.failed, 1u);
    }
    const HeapVector<uint8_t> previous = bytes;
    EXPECT_EQ(target.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eNoData);
    EXPECT_TRUE(std::ranges::equal(bytes, previous));
    EXPECT_NE(target.cache.GetOrCreateComputePipeline(available.compute.Get(), false), nullptr);
}

TEST(PipelineWarmup, EvictionKeepsRecordedUseAliveAndCollectionFitsResidentBudget)
{
    Device   device;
    Workload work(device);
    device.cache.SetPipelineWarmupCollection(true);
    RHIPipeline* first = device.cache.GetOrCreateComputePipeline(work.compute.Get(), false);
    ASSERT_NE(first, nullptr);
    const uint64_t id = first->GetStableId();
    RHICommandList commands;
    commands.BindPipeline(first);
    for (uint32_t i = 0; i < 256; ++i)
    {
        work.states.depthStencilState.frontOp.reference = i;
        ASSERT_NE(device.cache.GetOrCreateGfxPipeline(work.states, work.graphics.Get(), &work.layout, {}, false), nullptr);
    }
    ASSERT_EQ(device.deferred.size(), 1u);
    device.deferred.clear();
    EXPECT_FALSE(device.destroyed.contains(id));
    commands.Reset();
    EXPECT_TRUE(device.destroyed.contains(id));

    HeapVector<uint8_t> bytes;
    ASSERT_EQ(device.cache.ExportPipelineWarmup(bytes), PipelineWarmupStatus::eSuccess);
    Device     target;
    Workload   available(target);
    RHIShader* shaders[]{available.compute.Get(), available.graphics.Get()};
    EXPECT_EQ(target.cache.ImportPipelineWarmup(bytes, shaders).warmed, 256u);
    EXPECT_EQ(target.cache.GetPipelineCacheMetrics().evictions, 0u);
}
} // namespace
} // namespace zen::rc
