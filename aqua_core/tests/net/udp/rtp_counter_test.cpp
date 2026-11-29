#include "aqua/util/rtp_counter.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

namespace {

using aqua::util::extend_rtp_timestamp;

TEST(RtpCounterTest, FirstTimestampStartsAtRawValue)
{
    EXPECT_EQ(extend_rtp_timestamp(std::nullopt, 0x12345678u), 0x12345678u);
}

TEST(RtpCounterTest, ForwardWrapAdvancesOnePeriod)
{
    EXPECT_EQ(extend_rtp_timestamp(0xFFFFFF00u, 0x00000100u),
        0x1'0000'0100u);
}

TEST(RtpCounterTest, LateTimestampBeforeWrapStaysInPreviousPeriod)
{
    EXPECT_EQ(extend_rtp_timestamp(0x1'0000'0100u, 0xFFFFFE00u),
        0xFFFFFE00u);
}

TEST(RtpCounterTest, FirstCycleLargeBackwardRemainsConservativeForwardJump)
{
    EXPECT_EQ(extend_rtp_timestamp(100u, 40000u), 40000u);
}

TEST(RtpCounterTest, ExactHalfWindowDoesNotWrap)
{
    EXPECT_EQ(extend_rtp_timestamp(0u, 0x8000'0000u), 0x8000'0000u);
    EXPECT_EQ(extend_rtp_timestamp(0x8000'0000u, 0u), 0u);
}

} // namespace
