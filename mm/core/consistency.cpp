#include "core/consistency.h"

#include <algorithm>

namespace mm {
namespace {

// Walks the hard rung's bids (best first) against the easy rung's asks
// (best first), matching size while bid > ask.
void walk(const std::vector<Quote>& bids, const std::vector<Quote>& asks, const FeeSchedule& fees,
          Violation& v) {
    std::size_t bi = 0;
    std::size_t ai = 0;
    SizeCenti bid_left = bids.empty() ? 0 : bids[0].size;
    SizeCenti ask_left = asks.empty() ? 0 : asks[0].size;
    while (bi < bids.size() && ai < asks.size() && bids[bi].price > asks[ai].price) {
        const SizeCenti take = std::min(bid_left, ask_left);
        v.crossable_size += take;
        // Money and fees on whole contracts: Kalshi fills whole and
        // fractional contracts, but a fee is defined per order of C
        // contracts and we only ever trade whole ones.
        const auto whole =
            static_cast<Contracts>(std::min<SizeCenti>(take / 100, kMaxFeeContracts));
        if (whole > 0) {
            const Money gross = static_cast<Money>(bids[bi].price - asks[ai].price) * whole;
            v.crossable_gross += gross;
            v.crossable_net += gross - taker_fee(fees, whole, asks[ai].price) -
                               taker_fee(fees, whole, bids[bi].price);
        }
        bid_left -= take;
        ask_left -= take;
        if (bid_left == 0 && ++bi < bids.size()) {
            bid_left = bids[bi].size;
        }
        if (ask_left == 0 && ++ai < asks.size()) {
            ask_left = asks[ai].size;
        }
    }
}

}  // namespace

std::vector<Violation> find_violations(const Ladder& ladder, const FeeSchedule& fees) {
    std::vector<Violation> out;
    const auto& rungs = ladder.rungs();
    for (std::size_t e = 0; e < rungs.size(); ++e) {
        const OrderBook& easy = rungs[e].book;
        if (!easy.trusted()) {
            continue;
        }
        const auto ask = easy.best_ask();
        if (!ask) {
            continue;
        }
        for (std::size_t h = e + 1; h < rungs.size(); ++h) {
            const OrderBook& hard = rungs[h].book;
            if (!hard.trusted()) {
                continue;
            }
            const auto bid = hard.best_bid();
            if (!bid || bid->price <= ask->price) {
                continue;
            }
            Violation v;
            v.easy = e;
            v.hard = h;
            v.easy_market = rungs[e].market;
            v.hard_market = rungs[h].market;
            v.easy_strike = rungs[e].strike;
            v.hard_strike = rungs[h].strike;
            v.easy_ask = ask->price;
            v.hard_bid = bid->price;
            v.edge = bid->price - ask->price;
            v.top_size = std::min(bid->size, ask->size);
            walk(hard.bids(), easy.asks(), fees, v);
            out.push_back(std::move(v));
        }
    }
    return out;
}

}  // namespace mm
