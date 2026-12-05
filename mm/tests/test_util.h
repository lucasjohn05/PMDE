#pragma once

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

inline StrategyConfig strategy_config() {
    StrategyConfig c;
    c.fees = gas_fees();
    return c;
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
