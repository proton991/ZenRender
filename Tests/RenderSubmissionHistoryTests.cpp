#include "ZenRender/RDG/TestSupport/SubmissionHistory.h"

namespace zen::rc
{
struct RDGSubmissionTestAccess
{
    static size_t UnresolvedResources(const RenderSubmissionHistory& history)
    {
        return history.m_unresolved.size();
    }
};

namespace
{
using namespace zen::test::rdg;

template <typename State> constexpr bool HasPublicSubmissionMutation =
    requires(State& state) { state.Queue(); } || requires(State& state) { state.Accept(0, RHISubmissionDependency{}); }
    || requires(State& state) { state.FinishSubmission(); } || requires(State& state) { state.Fail(); };

static_assert(!HasPublicSubmissionMutation<RHISubmissionState>);

TEST(RenderSubmissionHistoryTest, ParallelReadersProtectOverwriteIncludingAliasedTimelines)
{
    for (bool alias : {false, true})
    {
        RHIQueueCapabilities queues = DistinctComputeQueues();
        queues.queueIds[2]          = alias ? 1 : 2;
        RenderSubmissionHistory history;
        HistoryInput            reads;
        reads.Add(RHICommandContextType::eAsyncCompute, 11, RHIAccessMode::eRead);
        reads.Add(RHICommandContextType::eTransfer, 11, RHIAccessMode::eRead);
        RenderSubmissionUpdate readers;
        ASSERT_TRUE(PrepareHistory(history, reads, readers, queues));
        EXPECT_TRUE(readers.schedule.groups[1].predecessors.empty());
        EXPECT_EQ(history.Find(11), nullptr);
        const SmallVector<uint64_t, 2> serials{91, 4};
        AcceptHistory(history, readers, serials);
        ASSERT_NE(history.Find(11), nullptr);
        ExpectPoint(history.Find(11)->readers[1].point, RHICommandContextType::eAsyncCompute, 91);
        ExpectPoint(history.Find(11)->readers[2].point, RHICommandContextType::eTransfer, 4);
        HistoryInput write;
        write.Add(RHICommandContextType::eGraphics, 11, RHIAccessMode::eReadWrite);
        RenderSubmissionUpdate overwrite;
        ASSERT_TRUE(PrepareHistory(history, write, overwrite, queues));
        ASSERT_EQ(overwrite.schedule.groups[0].externalPredecessors.size(), 2u);
        EXPECT_EQ(history.Find(11)->writer.point.IsValid(), false);
        const SmallVector<uint64_t, 1> graphics{7};
        AcceptHistory(history, overwrite, graphics);
        EXPECT_FALSE(history.Find(11)->readers[1].point.IsValid());
        EXPECT_FALSE(history.Find(11)->readers[2].point.IsValid());
        ExpectPoint(history.Find(11)->writer.point, RHICommandContextType::eGraphics, 7);
    }
}

TEST(RenderSubmissionHistoryTest, CurrentAndEarlierFrameReferencesStayExactBeforeAcceptance)
{
    RenderSubmissionHistory history;
    HistoryInput            input;
    input.Add(RHICommandContextType::eTransfer, 22, RHIAccessMode::eReadWrite);
    input.Add(RHICommandContextType::eGraphics, 33, RHIAccessMode::eRead);
    input.Add(RHICommandContextType::eAsyncCompute, 22, RHIAccessMode::eRead);
    RenderSubmissionUpdate frame;
    ASSERT_TRUE(PrepareHistory(history, input, frame));
    EXPECT_TRUE(frame.schedule.groups[1].predecessors.empty());
    ASSERT_EQ(frame.schedule.groups[2].predecessors.size(), 1u);
    EXPECT_EQ(frame.schedule.groups[2].predecessors[0], 0u);
    EXPECT_FALSE(history.Commit(frame));
    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*frame.state));
    ASSERT_TRUE(history.Commit(frame));
    HistoryInput overwrite;
    overwrite.Add(RHICommandContextType::eTransfer, 22, RHIAccessMode::eReadWrite);
    RenderSubmissionUpdate later;
    ASSERT_TRUE(PrepareHistory(history, overwrite, later));
    ASSERT_EQ(later.externalPoints.size(), 2u);
    EXPECT_EQ(later.externalPoints[0].state.Get(), frame.state.Get());
    EXPECT_EQ(later.externalPoints[0].group, 0u);
    EXPECT_EQ(later.externalPoints[1].state.Get(), frame.state.Get());
    EXPECT_EQ(later.externalPoints[1].group, 2u);
    RHISubmissionDependency resolved;
    EXPECT_EQ(later.externalPoints[1].Resolve(resolved), RHISubmissionPointStatus::ePending);
    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*frame.state, 0, {RHICommandContextType::eTransfer, 8}));
    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*frame.state, 1, {RHICommandContextType::eGraphics, 100}));
    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*frame.state, 2, {RHICommandContextType::eAsyncCompute, 3}));
    ExpectPoint(later.externalPoints[1], RHICommandContextType::eAsyncCompute, 3);
    ASSERT_TRUE(RHISubmissionStateTestAccess::FinishSubmission(*frame.state));
    ASSERT_TRUE(history.ResolveAccepted());
    EXPECT_FALSE(history.Find(22)->readers[1].point.state);
    ExpectPoint(history.Find(22)->readers[1].point, RHICommandContextType::eAsyncCompute, 3);
}

TEST(RenderSubmissionHistoryTest, LayoutChangesWaitForAllReadersAndEstablishNewReaderEpoch)
{
    RenderSubmissionHistory history;
    HistoryInput            input;
    input.Add(RHICommandContextType::eGraphics, 44, RHIAccessMode::eRead, RHITextureUsage::eSampled);
    input.Add(RHICommandContextType::eAsyncCompute, 44, RHIAccessMode::eRead, RHITextureUsage::eSampled);
    RenderSubmissionUpdate readers;
    ASSERT_TRUE(PrepareHistory(history, input, readers));
    // The first reader establishes the initially undefined layout; the next consumes it.
    ASSERT_EQ(readers.schedule.groups[1].predecessors.size(), 1u);
    const SmallVector<uint64_t, 2> serials{5, 9};
    AcceptHistory(history, readers, serials);
    HistoryInput transition;
    transition.Add(RHICommandContextType::eTransfer, 44, RHIAccessMode::eRead, RHITextureUsage::eTransferSrc);
    RenderSubmissionUpdate changed;
    ASSERT_TRUE(PrepareHistory(history, transition, changed));
    EXPECT_EQ(changed.schedule.groups[0].externalPredecessors.size(), 2u);
    const SmallVector<uint64_t, 1> copied{2};
    AcceptHistory(history, changed, copied);
    EXPECT_EQ(history.Find(44)->layoutUsage, RHITextureUsage::eTransferSrc);
    EXPECT_FALSE(history.Find(44)->readers[0].point.IsValid());
    EXPECT_FALSE(history.Find(44)->readers[1].point.IsValid());
    HistoryInput next;
    next.Add(RHICommandContextType::eGraphics, 44, RHIAccessMode::eRead, RHITextureUsage::eTransferSrc);
    RenderSubmissionUpdate read;
    ASSERT_TRUE(PrepareHistory(history, next, read));
    ASSERT_EQ(read.schedule.groups[0].externalPredecessors.size(), 1u);
    ExpectPoint(read.externalPoints[read.schedule.groups[0].externalPredecessors[0]], RHICommandContextType::eTransfer, 2);
}

TEST(RenderSubmissionHistoryTest, RejectionInvalidationAndPartialFailurePreserveTransactions)
{
    RenderSubmissionHistory history;
    HistoryInput            input;
    input.Add(RHICommandContextType::eTransfer, 55, RHIAccessMode::eReadWrite);
    RenderSubmissionUpdate upload;
    ASSERT_TRUE(PrepareHistory(history, input, upload));
    const SmallVector<uint64_t, 1> serials{6};
    AcceptHistory(history, upload, serials);
    HistoryInput use;
    use.Add(RHICommandContextType::eAsyncCompute, 55, RHIAccessMode::eReadWrite);
    use.Add(RHICommandContextType::eGraphics, 66, RHIAccessMode::eReadWrite);
    RenderSubmissionUpdate rejected;
    ASSERT_TRUE(PrepareHistory(history, use, rejected));
    EXPECT_FALSE(history.Commit(rejected));
    ExpectPoint(history.Find(55)->writer.point, RHICommandContextType::eTransfer, 6);
    history.Erase(66); // Any external invalidation invalidates an already prepared delta.
    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*rejected.state));
    EXPECT_FALSE(history.Commit(rejected));
    ExpectPoint(history.Find(55)->writer.point, RHICommandContextType::eTransfer, 6);
    RenderSubmissionUpdate accepted;
    ASSERT_TRUE(PrepareHistory(history, use, accepted));
    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*accepted.state));
    ASSERT_TRUE(history.Commit(accepted));
    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*accepted.state, 0, {RHICommandContextType::eAsyncCompute, 7}));
    ASSERT_TRUE(history.ResolveAccepted());
    EXPECT_TRUE(history.Find(55)->writer.point.state); // Keep failure provenance until batch success.
    RenderSubmissionUpdate dependent;
    ASSERT_TRUE(PrepareHistory(history, input, dependent));
    RHISubmissionStateTestAccess::Fail(*accepted.state);
    EXPECT_FALSE(history.CanCommit(dependent));
    EXPECT_FALSE(history.ResolveAccepted());
    EXPECT_EQ(history.Find(55), nullptr);
    EXPECT_EQ(history.Find(66), nullptr);

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 0u);
}

TEST(RenderSubmissionHistoryTest, ResolvesOnlyOutstandingResourcesAcrossOverlappingTickets)
{
    RenderSubmissionHistory history;

    HistoryInput input;

    input.Add(RHICommandContextType::eTransfer, 11, RHIAccessMode::eReadWrite);

    RenderSubmissionUpdate complete;

    ASSERT_TRUE(PrepareHistory(history, input, complete));

    const SmallVector<uint64_t, 1> serials{1};

    AcceptHistory(history, complete, serials);

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 0u);

    input = {};

    input.Add(RHICommandContextType::eGraphics, 22, RHIAccessMode::eReadWrite);

    input.Add(RHICommandContextType::eAsyncCompute, 33, RHIAccessMode::eRead);

    RenderSubmissionUpdate first;

    ASSERT_TRUE(PrepareHistory(history, input, first));

    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*first.state));

    ASSERT_TRUE(history.Commit(first));

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 2u);

    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*first.state, 0, {RHICommandContextType::eGraphics, 2}));

    ASSERT_TRUE(history.ResolveAccepted());

    // Acceptance of one group must retain failure provenance until the whole batch finishes.
    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 2u);

    input = {};

    input.Add(RHICommandContextType::eGraphics, 22, RHIAccessMode::eReadWrite);

    RenderSubmissionUpdate second;

    ASSERT_TRUE(PrepareHistory(history, input, second));

    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*second.state));

    ASSERT_TRUE(history.Commit(second));

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 2u);

    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*first.state, 1, {RHICommandContextType::eAsyncCompute, 3}));

    ASSERT_TRUE(RHISubmissionStateTestAccess::FinishSubmission(*first.state));

    ASSERT_TRUE(history.ResolveAccepted());

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 1u);

    EXPECT_FALSE(history.Find(33)->readers[1].point.state);

    EXPECT_EQ(history.Find(22)->writer.point.state.Get(), second.state.Get());

    ExpectPoint(history.Find(11)->writer.point, RHICommandContextType::eTransfer, 1);

    ASSERT_TRUE(RHISubmissionStateTestAccess::Accept(*second.state, 0, {RHICommandContextType::eGraphics, 4}));

    ASSERT_TRUE(RHISubmissionStateTestAccess::FinishSubmission(*second.state));

    ASSERT_TRUE(history.ResolveAccepted());

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 0u);

    ExpectPoint(history.Find(22)->writer.point, RHICommandContextType::eGraphics, 4);

    RenderSubmissionUpdate erased;

    ASSERT_TRUE(PrepareHistory(history, input, erased));

    ASSERT_TRUE(RHISubmissionStateTestAccess::Queue(*erased.state));

    ASSERT_TRUE(history.Commit(erased));

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 1u);

    history.Erase(22);

    EXPECT_EQ(RDGSubmissionTestAccess::UnresolvedResources(history), 0u);

    RHISubmissionStateTestAccess::Fail(*erased.state);

    EXPECT_TRUE(history.ResolveAccepted());

    ExpectPoint(history.Find(11)->writer.point, RHICommandContextType::eTransfer, 1);
}

TEST(RenderSubmissionHistoryTest, SameQueueReadersAccumulateScopesWithoutLosingPriorWriter)
{
    RenderSubmissionHistory history;
    HistoryInput            input;
    input.Add(RHICommandContextType::eGraphics, 77, RHIAccessMode::eReadWrite);
    RenderSubmissionUpdate writer;
    ASSERT_TRUE(PrepareHistory(history, input, writer));
    const SmallVector<uint64_t, 1> first{3};
    AcceptHistory(history, writer, first);
    input.accesses[0][0].access.accessMode  = RHIAccessMode::eRead;
    input.accesses[0][0].access.accessFlags = int64_t(RHIAccessFlagBits::eShaderRead);
    RenderSubmissionUpdate reader;
    ASSERT_TRUE(PrepareHistory(history, input, reader));
    const SmallVector<uint64_t, 1> second{4};
    AcceptHistory(history, reader, second);
    input.accesses[0][0].access.pipelineStages = int64_t(RHIPipelineStageFlagBits::eVertexShader);
    ASSERT_TRUE(PrepareHistory(history, input, reader));
    const SmallVector<uint64_t, 1> third{5};
    AcceptHistory(history, reader, third);
    const RenderResourceHistory* state = history.Find(77);
    ASSERT_NE(state, nullptr);
    ExpectPoint(state->writer.point, RHICommandContextType::eGraphics, 3);
    ExpectPoint(state->readers[0].point, RHICommandContextType::eGraphics, 5);
    EXPECT_TRUE(state->readers[0].access.pipelineStages.HasFlag(RHIPipelineStageFlagBits::eVertexShader));
    EXPECT_TRUE(state->readers[0].access.pipelineStages.HasFlag(RHIPipelineStageFlagBits::eFragmentShader));
}

TEST(RenderSubmissionHistoryTest, CompatibleImageUsagesKeepEveryReaderStageForOverwrite)
{
    RenderSubmissionHistory history;
    HistoryInput            input;
    input.Add(RHICommandContextType::eGraphics, 88, RHIAccessMode::eRead, RHITextureUsage::eSampled);
    input.accesses[0][0].access.pipelineStages = int64_t(RHIPipelineStageFlagBits::eVertexShader);
    input.Add(RHICommandContextType::eGraphics, 88, RHIAccessMode::eRead, RHITextureUsage::eInputAttachment);
    input.accesses[1][0].access.accessFlags = int64_t(RHIAccessFlagBits::eInputAttachmentRead);
    RenderSubmissionUpdate readers;
    ASSERT_TRUE(PrepareHistory(history, input, readers));
    const SmallVector<uint64_t, 2> serials{2, 3};
    AcceptHistory(history, readers, serials);
    const RenderResourceUse& reader = history.Find(88)->readers[0];
    ExpectPoint(reader.point, RHICommandContextType::eGraphics, 3);
    EXPECT_TRUE(reader.access.pipelineStages.HasFlag(RHIPipelineStageFlagBits::eVertexShader));
    EXPECT_TRUE(reader.access.pipelineStages.HasFlag(RHIPipelineStageFlagBits::eFragmentShader));
    EXPECT_TRUE(reader.access.accessFlags.HasFlag(RHIAccessFlagBits::eShaderRead));
    EXPECT_TRUE(reader.access.accessFlags.HasFlag(RHIAccessFlagBits::eInputAttachmentRead));
}
} // namespace
} // namespace zen::rc
