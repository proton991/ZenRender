#pragma once
#include "ZenRender/RDG/detail/RenderSubmissionHistory.h"
#include "ZenRHI/TestSupport/FakeRHI.h"

// Shared setup for RDG unit tests and host integration tests that seed prior queue uses.
namespace zen::test::rdg
{
using namespace zen::rc;
struct HistoryInput
{
    RDGSchedule                                    schedule;
    HeapVector<HeapVector<RenderSubmissionAccess>> accesses;

    void Add(RHICommandContextType queue,
             uint64_t              resourceId,
             RHIAccessMode         mode,
             RHITextureUsage       usage = RHITextureUsage::eMax)
    {
        RDGSubmissionGroup& group = schedule.groups.emplace_back();
        group.id                  = uint32_t(schedule.groups.size() - 1);
        group.queue               = queue;
        RenderSubmissionAccess access;
        access.resourceId          = resourceId;
        access.shared              = true;
        access.texture             = usage != RHITextureUsage::eMax;
        access.access.accessMode   = mode;
        access.access.textureUsage = usage;
        access.access.bufferUsage.SetFlag(queue != RHICommandContextType::eTransfer ? RHIBufferUsageFlagBits::eStorageBuffer
                                          : mode == RHIAccessMode::eRead ? RHIBufferUsageFlagBits::eTransferSrcBuffer
                                                                         : RHIBufferUsageFlagBits::eTransferDstBuffer);
        access.access.pipelineStages.SetFlag(
            queue == RHICommandContextType::eGraphics       ? RHIPipelineStageFlagBits::eFragmentShader
            : queue == RHICommandContextType::eAsyncCompute ? RHIPipelineStageFlagBits::eComputeShader
                                                            : RHIPipelineStageFlagBits::eTransfer);
        access.access.accessFlags.SetFlag(
            queue == RHICommandContextType::eTransfer
                ? (mode == RHIAccessMode::eRead ? RHIAccessFlagBits::eTransferRead : RHIAccessFlagBits::eTransferWrite)
                : (mode == RHIAccessMode::eRead ? RHIAccessFlagBits::eShaderRead : RHIAccessFlagBits::eShaderWrite));
        accesses.emplace_back().push_back(access);
    }
};

inline bool PrepareHistory(RenderSubmissionHistory&    history,
                           const HistoryInput&         input,
                           RenderSubmissionUpdate&     update,
                           const RHIQueueCapabilities& queues = fake::DistinctComputeQueues())
{
    return history.Prepare(input.schedule, input.accesses, queues, update);
}

inline void AcceptHistory(RenderSubmissionHistory& history, RenderSubmissionUpdate& update, VectorView<const uint64_t> serials)
{
    ASSERT_EQ(serials.size(), update.schedule.groups.size());
    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*update.state));
    ASSERT_TRUE(history.Commit(update));
    for (size_t i = 0; i < serials.size(); ++i)
    {
        ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(
            *update.state, uint32_t(i), {static_cast<RHICommandContextType>(update.schedule.groups[i].queue), serials[i]}));
    }
    ASSERT_TRUE(RHISubmissionStateTestAccess::FinishSubmission(*update.state));
    ASSERT_TRUE(history.ResolveAccepted());
}
} // namespace zen::test::rdg
