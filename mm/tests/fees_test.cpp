#include "core/fees.h"

#include <gtest/gtest.h>

#include <stdexcept>

namespace mm {
namespace {

// Sizes are hundredths of a contract: 1000 is 10 contracts.
TEST(Fees, QuadraticRoundedUpToTheCent) {
    FeeSchedule f;
    // 0.07 * 10 * 0.5 * 0.5 = 0.175 -> 18 cents.
    EXPECT_EQ(taker_fee(f, 1000, 5000), 18 * kCent);
    // 0.07 * 1 * 0.99 * 0.01 = 0.000693 -> 1 cent.
    EXPECT_EQ(taker_fee(f, 100, 9900), 1 * kCent);
    // 0.07 * 100 * 0.4 * 0.6 = 1.68 exactly -> 168 cents, no round-up.
    EXPECT_EQ(taker_fee(f, 10000, 4000), 168 * kCent);
    // Maker: 0.0175 * 100 * 0.4 * 0.6 = 0.42.
    EXPECT_EQ(maker_fee(f, 10000, 4000), 42 * kCent);
    // Nothing at the bounds.
    EXPECT_EQ(taker_fee(f, 500, 0), 0);
    EXPECT_EQ(taker_fee(f, 500, 10000), 0);
}

TEST(Fees, FractionalContracts) {
    FeeSchedule f;
    // 0.07 * 0.37 * 0.5 * 0.5 = 0.006475 -> 1 cent.
    EXPECT_EQ(taker_fee(f, 37, 5000), 1 * kCent);
    // 0.07 * 104.17 * 0.4 * 0.6 = 1.750056 -> 176 cents.
    EXPECT_EQ(taker_fee(f, 10417, 4000), 176 * kCent);
}

TEST(Fees, LargeSizesDoNotOverflow) {
    FeeSchedule f;
    // 0.07 * 1e5 * 0.25 = 1750 dollars: past int64 in the intermediate
    // product at 100% rates, so the arithmetic is 128-bit.
    EXPECT_EQ(taker_fee(f, 10'000'000, 5000), 175000 * kCent);
    f.taker_rate_ppm = 1'000'000;
    EXPECT_EQ(taker_fee(f, kMaxFeeSize, 5000), Money{250'000'000'000} * kCent);
}

TEST(Fees, MultiplierAndRangeChecks) {
    FeeSchedule f;
    f.multiplier_ppm = 500000;  // half
    EXPECT_EQ(taker_fee(f, 10000, 4000), 84 * kCent);
    f.multiplier_ppm = 333333;  // 0.07 * 0.333333 is not a whole ppm: refused
    EXPECT_THROW(taker_fee(f, 100, 5000), std::invalid_argument);
    FeeSchedule ok;
    EXPECT_THROW(taker_fee(ok, 0, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(ok, kMaxFeeSize + 1, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(ok, 100, 10001), std::invalid_argument);
}

}  // namespace
}  // namespace mm
