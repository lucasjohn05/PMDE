#include "core/ladder_model.h"

#include <gtest/gtest.h>

#include <cmath>
#include <numbers>
#include <random>
#include <vector>

namespace mm {
namespace {

TEST(LadderModel, ParamsMustBeFromTheSessionsDay) {
    // KXAAAGASD-26DEC05 opens 2026-12-04T13:00:00Z.
    const TimeMs day = 1'796'342'400'000;  // 2026-12-04T00:00:00Z
    const TimeMs open = day + 13 * 3'600'000;
    const TimeMs now = open + 3'600'000;
    ModelParams p;
    p.as_of = day + 12 * 3'600'000 + 30 * 60'000;  // 12:30Z, before the open
    EXPECT_EQ(params_stale(p, open, now), std::nullopt);
    p.as_of = day;
    EXPECT_EQ(params_stale(p, open, now), std::nullopt) << "midnight counts";
    p.as_of = day - 1;
    EXPECT_TRUE(params_stale(p, open, now)) << "yesterday's file";
    p.as_of = day - 24 * 3'600'000 + 12 * 3'600'000;  // the previous session's forecast
    EXPECT_TRUE(params_stale(p, open, now));
    p.as_of = now + 1;
    EXPECT_TRUE(params_stale(p, open, now)) << "from the future";
}

TEST(LadderModel, NormalCdf) {
    EXPECT_NEAR(normal_cdf(0), 0.5, 1e-15);
    EXPECT_NEAR(normal_cdf(1.959963984540054), 0.975, 1e-12);
    EXPECT_NEAR(normal_cdf(-1), 0.15865525393145707, 1e-12);
}

TEST(LadderModel, StudentTCdfAgainstClosedForms) {
    for (double t : {-30.0, -3.0, -0.7, 0.0, 0.25, 1.0, 4.0, 50.0}) {
        // df = 1 is the Cauchy distribution.
        EXPECT_NEAR(student_t_cdf(t, 1), 0.5 + std::atan(t) / std::numbers::pi, 1e-12) << t;
        // df = 2 has a closed form too.
        EXPECT_NEAR(student_t_cdf(t, 2), 0.5 + t / (2 * std::sqrt(2 + t * t)), 1e-12) << t;
    }
    // A table value: t(0.95, 5) = 2.015048.
    EXPECT_NEAR(student_t_cdf(2.015048373, 5), 0.95, 1e-8);
    // Large df tends to the normal.
    EXPECT_NEAR(student_t_cdf(1.3, 1e6), normal_cdf(1.3), 1e-6);
}

ModelParams params(double mean, double sigma) {
    ModelParams p;
    p.event = "G";
    p.mean = mean;
    p.sigma = sigma;
    return p;
}

// The rung pays on V > K with V on a 4-decimal grid: a forecast sitting
// exactly on the strike, with almost no spread, settles No.
TEST(LadderModel, StrictlyAboveOnAFourDecimalGrid) {
    EXPECT_LT(prob_above(params(3.4800, 1e-7), 34800), 1e-9);
    EXPECT_LT(prob_above(params(3.48004, 1e-7), 34800), 1e-9);      // rounds to 3.4800: No
    EXPECT_GT(prob_above(params(3.48006, 1e-7), 34800), 1 - 1e-9);  // rounds to 3.4801: Yes
    // With a real sigma the half-step shift is visible and small.
    const double p = prob_above(params(3.4800, 0.003), 34800);
    EXPECT_NEAR(p, 1 - normal_cdf(0.00005 / 0.003), 1e-12);
    EXPECT_LT(p, 0.5);
}

TEST(LadderModel, PricesEveryStrikeMonotone) {
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> mean(3.0, 4.0), sigma(0.0005, 0.05), df(1.0, 30.0);
    std::vector<StrikeE4> strikes;
    for (StrikeE4 k = 29000; k <= 41000; k += 50) {
        strikes.push_back(k);
    }
    for (int i = 0; i < 200; ++i) {
        ModelParams p = params(mean(rng), sigma(rng));
        if (i % 2) {
            p.df = df(rng);
        }
        auto fairs = price_ladder(p, strikes);
        ASSERT_EQ(fairs.size(), strikes.size());
        for (std::size_t j = 0; j < fairs.size(); ++j) {
            EXPECT_EQ(fairs[j].strike, strikes[j]);
            EXPECT_TRUE(valid_price(fairs[j].fair));
            if (j > 0) {
                EXPECT_LE(fairs[j].p_above, fairs[j - 1].p_above);
                EXPECT_LE(fairs[j].fair, fairs[j - 1].fair);
            }
        }
    }
}

TEST(LadderModel, FairIsRoundedBps) {
    ModelParams p = params(3.4812, 0.003);
    const std::vector<StrikeE4> strikes{34750, 34800, 34850};
    auto fairs = price_ladder(p, strikes);
    for (const auto& f : fairs) {
        EXPECT_EQ(f.fair, static_cast<Price>(std::lround(f.p_above * 10000)));
    }
    // Middle strike: P(X >= 3.48505) with X ~ N(3.4812, 0.003).
    EXPECT_NEAR(fairs[2].p_above, 1 - normal_cdf((3.48505 - 3.4812) / 0.003), 1e-12);
}

TEST(LadderModel, RejectsBadParamsAndUnsortedStrikes) {
    EXPECT_TRUE(validate(params(3.48, 0)).has_value());
    EXPECT_TRUE(validate(params(-1, 0.01)).has_value());
    EXPECT_TRUE(validate(params(NAN, 0.01)).has_value());
    ModelParams t = params(3.48, 0.01);
    t.df = 0.5;
    EXPECT_TRUE(validate(t).has_value());
    t.df = 4;
    EXPECT_FALSE(validate(t).has_value());
    t.mean_se = -1;
    EXPECT_TRUE(validate(t).has_value());
    const std::vector<StrikeE4> unsorted{34900, 34800};
    EXPECT_THROW(price_ladder(params(3.48, 0.01), unsorted), std::invalid_argument);
    EXPECT_THROW(price_ladder(params(3.48, 0), std::vector<StrikeE4>{34800}),
                 std::invalid_argument);
}

}  // namespace
}  // namespace mm
