#include "core/fees.h"

#include <gtest/gtest.h>

#include <stdexcept>

namespace mm {
namespace {

// Sizes are hundredths of a contract: 1000 is 10 contracts.
const FeeSchedule kGas = quadratic_fees(1'000'000);  // KXAAAGASD: quadratic x1

TEST(Fees, QuadraticRoundedUpToTheCent) {
    // 0.07 * 10 * 0.5 * 0.5 = 0.175 -> 18 cents.
    EXPECT_EQ(taker_fee(kGas, 1000, 5000), 18 * kCent);
    // 0.07 * 1 * 0.99 * 0.01 = 0.000693 -> 1 cent.
    EXPECT_EQ(taker_fee(kGas, 100, 9900), 1 * kCent);
    // 0.07 * 100 * 0.4 * 0.6 = 1.68 exactly -> 168 cents, no round-up.
    EXPECT_EQ(taker_fee(kGas, 10000, 4000), 168 * kCent);
    // Nothing at the bounds.
    EXPECT_EQ(taker_fee(kGas, 500, 0), 0);
    EXPECT_EQ(taker_fee(kGas, 500, 10000), 0);
}

TEST(Fees, AQuadraticSeriesHasNoMakerFee) {
    EXPECT_EQ(kGas.maker_rate_ppm, 0);
    EXPECT_EQ(maker_fee(kGas, 10000, 4000), 0);
    // A schedule with maker fees: 0.0175 * 100 * 0.4 * 0.6 = 0.42.
    const FeeSchedule maker{kTakerRatePpm, kMakerRatePpm, 1'000'000};
    EXPECT_EQ(maker_fee(maker, 10000, 4000), 42 * kCent);
}

TEST(Fees, AnUnsetScheduleIsRefused) {
    const FeeSchedule unset;
    EXPECT_FALSE(unset.is_set());
    EXPECT_THROW(taker_fee(unset, 100, 5000), std::invalid_argument);
    EXPECT_THROW(maker_fee(unset, 100, 5000), std::invalid_argument);
}

TEST(Fees, FractionalContracts) {
    // 0.07 * 0.37 * 0.5 * 0.5 = 0.006475 -> 1 cent.
    EXPECT_EQ(taker_fee(kGas, 37, 5000), 1 * kCent);
    // 0.07 * 104.17 * 0.4 * 0.6 = 1.750056 -> 176 cents.
    EXPECT_EQ(taker_fee(kGas, 10417, 4000), 176 * kCent);
}

TEST(Fees, LargeSizesDoNotOverflow) {
    // 0.07 * 1e5 * 0.25 = 1750 dollars: past int64 in the intermediate
    // product at 100% rates, so the arithmetic is 128-bit.
    EXPECT_EQ(taker_fee(kGas, 10'000'000, 5000), 175000 * kCent);
    const FeeSchedule full{1'000'000, 0, 1'000'000};
    EXPECT_EQ(taker_fee(full, kMaxFeeSize, 5000), Money{250'000'000'000} * kCent);
}

TEST(Fees, MultipliersAndRangeChecks) {
    EXPECT_EQ(taker_fee(quadratic_fees(500'000), 10000, 4000), 84 * kCent);  // half
    EXPECT_EQ(taker_fee(quadratic_fees(1'500'000), 10000, 4000), 252 * kCent);
    // 0.07 * 0.333333 is not a whole ppm: refused, not rounded.
    EXPECT_THROW(quadratic_fees(333'333), std::invalid_argument);
    EXPECT_THROW(quadratic_fees(10'000'100), std::invalid_argument) << "over 10x";
    EXPECT_THROW(quadratic_fees(-1), std::invalid_argument);
    EXPECT_THROW(taker_fee(kGas, 0, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(kGas, kMaxFeeSize + 1, 5000), std::invalid_argument);
    EXPECT_THROW(taker_fee(kGas, 100, 10001), std::invalid_argument);
}

}  // namespace
}  // namespace mm
