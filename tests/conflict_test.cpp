#include "ysftp/transfer/conflict.h"

#include <gtest/gtest.h>

namespace {

TEST(ConflictTest, MissingDestinationAlwaysTransfersFull) {
    const ysftp::FileMetadata src{true, 1024, 1000};
    const ysftp::FileMetadata dst{false, 0, 0};

    for (const ysftp::ConflictPolicy policy :
         {ysftp::ConflictPolicy::kOverwrite, ysftp::ConflictPolicy::kSkip,
          ysftp::ConflictPolicy::kNewer, ysftp::ConflictPolicy::kResume}) {
        const ysftp::ConflictDecision d = ysftp::DecideConflict(policy, src, dst);
        EXPECT_EQ(d.action, ysftp::ConflictAction::kTransferFull);
        EXPECT_EQ(d.start_offset, 0U);
    }
}

TEST(ConflictTest, OverwriteAndSkipPolicies) {
    const ysftp::FileMetadata src{true, 200, 1000};
    const ysftp::FileMetadata dst{true, 100, 2000};

    const ysftp::ConflictDecision ow =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kOverwrite, src, dst);
    EXPECT_EQ(ow.action, ysftp::ConflictAction::kTransferFull);

    const ysftp::ConflictDecision sk =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kSkip, src, dst);
    EXPECT_EQ(sk.action, ysftp::ConflictAction::kSkip);
}

TEST(ConflictTest, NewerPolicyComparesMtime) {
    const ysftp::FileMetadata src{true, 500, 2000};
    const ysftp::FileMetadata dst_older{true, 500, 1999};
    const ysftp::FileMetadata dst_same{true, 500, 2000};
    const ysftp::FileMetadata dst_newer{true, 500, 2001};

    EXPECT_EQ(ysftp::DecideConflict(ysftp::ConflictPolicy::kNewer, src, dst_older).action,
              ysftp::ConflictAction::kTransferFull);
    EXPECT_EQ(ysftp::DecideConflict(ysftp::ConflictPolicy::kNewer, src, dst_same).action,
              ysftp::ConflictAction::kSkip);
    EXPECT_EQ(ysftp::DecideConflict(ysftp::ConflictPolicy::kNewer, src, dst_newer).action,
              ysftp::ConflictAction::kSkip);
}

TEST(ConflictTest, ResumePolicyHandlesEmptyPartialCompleteAndLarger) {
    const ysftp::FileMetadata src{true, 1000, 500};

    const ysftp::ConflictDecision empty_dst =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kResume, src, {true, 0, 400});
    EXPECT_EQ(empty_dst.action, ysftp::ConflictAction::kTransferFull);
    EXPECT_EQ(empty_dst.start_offset, 0U);

    const ysftp::ConflictDecision partial_dst =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kResume, src, {true, 400, 400});
    EXPECT_EQ(partial_dst.action, ysftp::ConflictAction::kResume);
    EXPECT_EQ(partial_dst.start_offset, 400U);

    const ysftp::ConflictDecision complete_dst =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kResume, src, {true, 1000, 400});
    EXPECT_EQ(complete_dst.action, ysftp::ConflictAction::kSkip);

    const ysftp::ConflictDecision larger_dst =
        ysftp::DecideConflict(ysftp::ConflictPolicy::kResume, src, {true, 1200, 400});
    EXPECT_EQ(larger_dst.action, ysftp::ConflictAction::kErrorDstLarger);
}

TEST(ConflictTest, GetConflictStrategyReturnsReusableStatelessInstances) {
    const ysftp::ConflictStrategy& first =
        ysftp::GetConflictStrategy(ysftp::ConflictPolicy::kResume);
    const ysftp::ConflictStrategy& second =
        ysftp::GetConflictStrategy(ysftp::ConflictPolicy::kResume);
    EXPECT_EQ(&first, &second);
    const ysftp::ConflictDecision d = first.Decide({true, 100, 10}, {true, 50, 10});
    EXPECT_EQ(d.action, ysftp::ConflictAction::kResume);
    EXPECT_EQ(d.start_offset, 50U);
}

}  // namespace
