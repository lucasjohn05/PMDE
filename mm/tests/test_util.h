#pragma once

#include <cmath>
#include <string>
#include <vector>

#include "core/events.h"
#include "core/fees.h"
#include "core/strategy.h"

namespace mm::test {

// KXAAAGASD's fees as Kalshi's series API gives them (quadratic x1: no
// maker fee).
inline FeeSchedule gas_fees() { return quadratic_fees(1'000'000); }

// A schedule with maker fees (0.0175), to test the maker path.
inline FeeSchedule with_maker_fees() { return {kTakerRatePpm, kMakerRatePpm, 1'000'000}; }

// Quotes the model's own fair value (FairMode::kModel), which most tests
// check prices against; the mid-anchored default has its own tests.
inline StrategyConfig strategy_config() {
    StrategyConfig c;
    c.fees = gas_fees();
    c.fair_mode = FairMode::kModel;
    return c;
}

// A gas-model forecast made from a normal distribution, for tests: P(V > K)
// for every strike from lo to hi, $0.005 apart, V on AAA's 4-decimal grid
// (a value on the strike settles No: the strike moves up half a step).
// c is the strike's distance from `mean`. Fitted everywhere, with a flat
// calibration error `error` (0.02: a 2c half-spread).
inline ModelParams normal_params(const std::string& event, double mean, double sigma,
                                 StrikeE4 lo = 34000, StrikeE4 hi = 36000, double error = 0.02) {
    ModelParams p;
    p.event = event;
    p.source = "test: normal";
    for (StrikeE4 k = lo; k <= hi; k += 50) {
        const double z = (static_cast<double>(k) / 1e4 + 0.00005 - mean) / sigma;
        p.strikes.push_back(
            {k, (static_cast<double>(k) / 1e4 - mean) * 100, 0.5 * std::erfc(z / std::sqrt(2.0))});
    }
    p.fitted_lo_c = -1000;
    p.fitted_hi_c = 1000;
    p.calibration_error = {{0.0, error}};
    return p;
}

// A snapshot from YES-book prices: bids as YES bids, asks as YES asks
// (stored the Kalshi way, as NO bids at 10000 - ask). Sizes in contracts.
struct PxSz {
    Price price;
    int contracts;
};

inline BookSnapshot snapshot(const std::string& market, std::vector<PxSz> bids,
                             std::vector<PxSz> asks, TimeMs ts = 0) {
    BookSnapshot s;
    s.market = market;
    s.ts = ts;
    for (auto [p, c] : bids) {
        s.yes.push_back({p, SizeCenti{c} * 100});
    }
    for (auto [p, c] : asks) {
        s.no.push_back({complement(p), SizeCenti{c} * 100});
    }
    return s;
}

}  // namespace mm::test
