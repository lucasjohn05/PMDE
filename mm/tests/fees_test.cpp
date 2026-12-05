#include "core/fees.h"

#include <gtest/gtest.h>

#include <stdexcept>

namespace mm {
namespace {

TEST(Fees, QuadraticRoundedUpToTheCent) {
    FeeSchedule f;
    // 0.07 * 10 * 0.5 * 0.5 = 0.175 -> 18 cents.
    EXPECT_EQ(taker_fee(f, 10, 5000), 18 * kCent);
    // 0.07 * 1 * 0.99 * 0.01 = 0.000693 -> 1 cent.
    EXPECT_EQ(taker_fee(f, 1, 9900), 1 * kCent);
    // 0.07 * 100 * 0.4 * 0.6 = 1.68 exactly -> 168 cents, no round-up.
    EXPECT_EQ(taker_fee(f, 100, 4000), 168 * kCent);
    // Maker: 0.0175 * 100 * 0.4 * 0.6 = 0.42.
    EXPECT_EQ(maker_fee(f, 100, 4000), 42 * kCent);
    // Nothing at the bounds.
    EXPECT_EQ(taker_fee(f, 5, 0), 0);
    EXPECT_EQ(taker_fee(f, 5, 10000), 0);
    // The largest fee computed does not overflow: 0.07 * 1e5 * 0.25 = 1750.
    EXPECT_EQ(taker_fee(f, kMaxFeeContracts, 5000), 175000 * kCent);
}

TEST(Fees, MultiplierAndRangeChecks) {
    FeeSchedule f;
    f.multiplier_ppm = 500000;  // half
    EXPECT_EQ(taker_fee(f, 100, 4000), 84 * kCent);
    f.multiplier_ppm = 333333;  // 0.07 * 0.333333 is not a whole ppm: refused
    EXPECT_THROW(taker_fee(f, 1, 5000), std::invalid_argument);
    FeeSchedule ok;
    EXPECT_THROW(taker_fee(ok, 0, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(ok, kMaxFeeContracts + 1, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(ok, 1, 10001), std::invalid_argument);
}

}  // namespace
}  // namespace mm
