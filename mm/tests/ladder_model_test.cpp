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

ModelParams three(double p0, double p1, double p2) {
    ModelParams p;
    p.event = "E";
    p.strikes = {{34800, -1.0, p0}, {34850, -0.5, p1}, {34900, 0.0, p2}};
    p.fitted_lo_c = -2.5;
    p.fitted_hi_c = 6.0;
    p.calibration_error = {{-1.0, 0.01}, {1.0, 0.03}};
    return p;
}

TEST(LadderModel, IsotonicPoolsAdjacentViolators) {
    auto fit = [](std::vector<double> y) { return non_increasing(y); };
    const auto pooled = fit({0.9, 0.95, 0.5});
    ASSERT_EQ(pooled.size(), 3u);
    EXPECT_DOUBLE_EQ(pooled[0], 0.925);
    EXPECT_DOUBLE_EQ(pooled[1], 0.925);
    EXPECT_DOUBLE_EQ(pooled[2], 0.5);
    const auto f = fit({0.9, 0.8, 0.85, 0.86});
    ASSERT_EQ(f.size(), 4u);
    EXPECT_DOUBLE_EQ(f[0], 0.9);
    for (std::size_t i = 1; i < 4; ++i) {
        EXPECT_NEAR(f[i], (0.8 + 0.85 + 0.86) / 3, 1e-12) << "a later rise pools the earlier block";
    }
    EXPECT_EQ(fit({0.9, 0.9, 0.2}), (std::vector<double>{0.9, 0.9, 0.2})) << "already monotone";
    EXPECT_TRUE(fit({}).empty());
}

TEST(LadderModel, IsotonicIsMonotoneAndKeepsTheMean) {
    std::mt19937 rng(5);
    std::uniform_real_distribution<double> u(0, 1);
    for (int trial = 0; trial < 500; ++trial) {
        std::vector<double> y(1 + static_cast<std::size_t>(trial % 20));
        for (double& v : y) {
            v = u(rng);
        }
        const auto f = non_increasing(y);
        ASSERT_EQ(f.size(), y.size());
        double sy = 0, sf = 0;
        for (std::size_t i = 0; i < y.size(); ++i) {
            sy += y[i];
            sf += f[i];
            if (i > 0) {
                ASSERT_LE(f[i], f[i - 1]) << "trial " << trial;
            }
        }
        EXPECT_NEAR(sf, sy, 1e-9) << "pooling replaces values by their mean";
    }
}

TEST(LadderModel, FairsAreTheModelsProbabilitiesMadeMonotone) {
    const ModelParams p = three(0.90, 0.95, 0.50);  // 3.485 above 3.480: a violation
    const std::vector<StrikeE4> strikes{34800, 34850, 34900, 34950};
    const auto f = price_ladder(p, strikes);
    ASSERT_EQ(f.size(), 4u);
    EXPECT_EQ(f[0].fair, 9250);
    EXPECT_EQ(f[0].moved, 250);
    EXPECT_EQ(f[1].fair, 9250);
    EXPECT_EQ(f[1].moved, -250);
    EXPECT_DOUBLE_EQ(f[1].p_raw, 0.95);
    EXPECT_EQ(f[2].fair, 5000);
    EXPECT_EQ(f[2].moved, 0);
    EXPECT_TRUE(f[2].quotable());
    EXPECT_EQ(f[3].why, NoFair::kNoForecast) << "a rung the model did not price";
    EXPECT_FALSE(f[3].quotable());
    EXPECT_STREQ(to_string(f[3].why), "no_forecast");
    // The fit runs over every strike the model gave, not only our rungs.
    const std::vector<StrikeE4> one{34850};
    EXPECT_EQ(price_ladder(p, one)[0].fair, 9250);
}

TEST(LadderModel, OnlyTheFittedRangeIsQuotable) {
    ModelParams p = three(0.9, 0.6, 0.3);
    p.strikes[0].c = -2.51;
    p.strikes[1].c = -2.5;  // the ends are inside
    p.strikes[2].c = 6.01;
    const std::vector<StrikeE4> strikes{34800, 34850, 34900};
    const auto f = price_ladder(p, strikes);
    EXPECT_EQ(f[0].why, NoFair::kOutsideFittedRange);
    EXPECT_EQ(f[0].fair, 9000) << "still priced, for the log";
    EXPECT_TRUE(f[1].quotable());
    EXPECT_EQ(f[2].why, NoFair::kOutsideFittedRange);
    EXPECT_STREQ(to_string(f[2].why), "outside_fitted_range");
}

TEST(LadderModel, CalibrationErrorIsInterpolatedInC) {
    const ModelParams p = three(0.9, 0.6, 0.3);  // 0.01 at -1c, 0.03 at +1c
    EXPECT_NEAR(calibration_error_at(p, 0.0), 0.02, 1e-12);
    EXPECT_NEAR(calibration_error_at(p, 0.5), 0.025, 1e-12);
    EXPECT_DOUBLE_EQ(calibration_error_at(p, -5.0), 0.01) << "flat beyond the ends";
    EXPECT_DOUBLE_EQ(calibration_error_at(p, 5.0), 0.03);
    const std::vector<StrikeE4> strikes{34850};
    EXPECT_NEAR(price_ladder(p, strikes)[0].calibration_error, 0.015, 1e-12);
}

TEST(LadderModel, RejectsBadParamsAndUnsortedStrikes) {
    EXPECT_EQ(validate(three(0.9, 0.6, 0.3)), std::nullopt);
    ModelParams p = three(0.9, 0.6, 0.3);
    std::swap(p.strikes[0], p.strikes[1]);
    EXPECT_TRUE(validate(p));
    p = three(0.9, 0.6, 1.2);
    EXPECT_TRUE(validate(p)) << "not a probability";
    p = three(0.9, 0.6, 0.3);
    p.fitted_lo_c = 7;
    EXPECT_TRUE(validate(p)) << "range backwards";
    p = three(0.9, 0.6, 0.3);
    p.calibration_error.clear();
    EXPECT_TRUE(validate(p));
    p = three(0.9, 0.6, 0.3);
    p.calibration_error[1].c = -2;
    EXPECT_TRUE(validate(p));
    p = three(0.9, 0.6, 0.3);
    p.event.clear();
    EXPECT_TRUE(validate(p));
    const std::vector<StrikeE4> backwards{34900, 34800};
    EXPECT_THROW(price_ladder(three(0.9, 0.6, 0.3), backwards), std::invalid_argument);
    p = three(0.9, 0.6, 0.3);
    p.strikes.clear();
    EXPECT_THROW(price_ladder(p, backwards), std::invalid_argument);
}

}  // namespace
}  // namespace mm
