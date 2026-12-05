#pragma once

#include <string>
#include <vector>

#include "core/events.h"

namespace mm::test {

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
