#include "core/quoter.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace mm {
namespace {

Price floor_tick(Price p) {
    const Price r = p % kTick;
    return r < 0 ? p - r - kTick : p - r;
}

Price ceil_tick(Price p) {
    const Price f = floor_tick(p);
    return f == p ? p : f + kTick;
}

}  // namespace

std::vector<Price> fair_sensitivity(const ModelParams& p, std::span<const StrikeE4> strikes) {
    std::vector<Price> out(strikes.size(), 0);
    if (p.mean_se <= 0) {
        return out;
    }
    ModelParams up = p;
    ModelParams down = p;
    up.mean += p.mean_se;
    down.mean -= p.mean_se;
    for (std::size_t i = 0; i < strikes.size(); ++i) {
        const double d = std::fabs(prob_above(up, strikes[i]) - prob_above(down, strikes[i])) / 2;
        out[i] = static_cast<Price>(std::lround(d * kMaxPrice));
    }
    return out;
}

std::vector<TargetQuote> make_quotes(const Ladder& ladder, std::span<const StrikeFair> fairs,
                                     std::span<const Price> sensitivity,
                                     std::span<const SizeCenti> positions_centi,
                                     SizeCenti ladder_net_centi, const QuoterConfig& cfg) {
    const auto& rungs = ladder.rungs();
    const std::size_t n = rungs.size();
    if (fairs.size() != n || sensitivity.size() != n || positions_centi.size() != n) {
        throw std::invalid_argument("make_quotes: inputs must be aligned with the ladder");
    }
    std::vector<TargetQuote> q(n);
    for (std::size_t i = 0; i < n; ++i) {
        TargetQuote& t = q[i];
        t.size = cfg.size;
        t.fair = fairs[i].fair;
        const double widen = cfg.uncertainty_mult * static_cast<double>(sensitivity[i]);
        t.half_spread = std::clamp<Price>(
            cfg.base_half_spread + static_cast<Price>(std::lround(widen)), cfg.base_half_spread,
            std::max(cfg.base_half_spread, cfg.max_half_spread));
        const SizeCenti skew_x100 = cfg.skew_per_contract * positions_centi[i] +
                                    cfg.ladder_skew_per_contract * ladder_net_centi;
        t.skew = static_cast<Price>(-skew_x100 / 100);
        if (!rungs[i].book.trusted()) {
            continue;  // never quote off a stale book
        }
        const Price reservation = t.fair + t.skew;
        Price bid = floor_tick(reservation - t.half_spread);
        Price ask = ceil_tick(reservation + t.half_spread);
        // Post only, in effect: do not cross what is resting.
        if (auto best_ask = rungs[i].book.best_ask()) {
            bid = std::min(bid, best_ask->price - kTick);
        }
        if (auto best_bid = rungs[i].book.best_bid()) {
            ask = std::max(ask, best_bid->price + kTick);
        }
        if (bid >= cfg.min_price && bid <= cfg.max_price) {
            t.bid = bid;
        }
        if (ask >= cfg.min_price && ask <= cfg.max_price) {
            t.ask = ask;
        }
    }
    // Bids never rise with the strike: lower a harder rung's bid to the
    // easier one's. A rung with no bid places no bound on the next.
    std::optional<Price> cap;
    for (std::size_t i = 0; i < n; ++i) {
        if (q[i].bid) {
            if (cap && *q[i].bid > *cap) {
                q[i].bid = *cap;
            }
            cap = q[i].bid;
        }
    }
    // Asks never rise with the strike: raise an easier rung's ask to the
    // harder one's, walking down from the hardest.
    std::optional<Price> floor;
    for (std::size_t i = n; i-- > 0;) {
        if (q[i].ask) {
            if (floor && *q[i].ask < *floor) {
                q[i].ask = *floor;
            }
            floor = q[i].ask;
        }
    }
    // The two passes compare bids with bids and asks with asks. One case is
    // left: an easier rung with an ask but no bid (its bid fell under
    // min_price) and a harder rung whose own inventory skew lifted its bid.
    // So check every bid against the lowest ask on any easier rung, and
    // lower it under that ask.
    std::optional<Price> lowest_easier_ask;
    for (std::size_t j = 0; j < n; ++j) {
        if (q[j].bid && lowest_easier_ask && *q[j].bid >= *lowest_easier_ask) {
            q[j].bid = *lowest_easier_ask - kTick;
        }
        if (q[j].ask) {
            lowest_easier_ask =
                lowest_easier_ask ? std::min(*lowest_easier_ask, *q[j].ask) : *q[j].ask;
        }
    }
    // Lowering a bid can push it under min_price; raising an ask past
    // max_price cannot happen (it only rises to an existing valid ask).
    for (auto& t : q) {
        if (t.bid && *t.bid < cfg.min_price) {
            t.bid.reset();
        }
    }
    return q;
}

MarketGap market_gap(const OrderBook& book, Price fair) {
    MarketGap g;
    if (auto b = book.best_bid()) {
        g.bid = b->price;
    }
    if (auto a = book.best_ask()) {
        g.ask = a->price;
    }
    if (g.bid && g.ask) {
        g.mid = (*g.bid + *g.ask) / 2;
        g.gap = std::abs(fair - *g.mid);
    } else if (g.bid) {
        g.gap = std::max(0, *g.bid - fair);
    } else if (g.ask) {
        g.gap = std::max(0, fair - *g.ask);
    }
    return g;
}

}  // namespace mm
