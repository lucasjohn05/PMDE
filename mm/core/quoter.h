#pragma once

#include <optional>
#include <span>
#include <vector>

#include "core/ladder.h"
#include "core/ladder_model.h"
#include "core/types.h"

namespace mm {

struct QuoterConfig {
    // Half the quoted spread before uncertainty: 2c a side by default.
    Price base_half_spread = 200;
    // Extra half-spread per bps of fair-value sensitivity to the model's
    // mean error (see fair_sensitivity), and a cap on the total.
    double uncertainty_mult = 1.0;
    Price max_half_spread = 2000;
    // Inventory skew: the reservation price moves down this much per YES
    // contract held on the rung itself, and per contract of the ladder's
    // net YES exposure (every rung is long the same settlement value).
    Price skew_per_contract = 20;
    Price ladder_skew_per_contract = 5;
    // Contracts per quote.
    Contracts size = 5;
    // Never bid below or offer above these (1c and 99c by default).
    Price min_price = kTick;
    Price max_price = kMaxPrice - kTick;
};

// What we want resting on one rung. A side is absent when it would be
// outside [min_price, max_price], when the book is not trusted, or when the
// rung has no fair value.
struct TargetQuote {
    std::optional<Price> bid;
    std::optional<Price> ask;
    Contracts size = 0;
    Price fair = 0;
    Price half_spread = 0;
    Price skew = 0;  // reservation - fair
};

// How far each strike's fair value moves (bps) when the mean moves by one
// standard error: half of |P(mean + se) - P(mean - se)|. It is largest at
// the strikes near the mean, where an error in the forecast costs most,
// and zero when mean_se is zero.
std::vector<Price> fair_sensitivity(const ModelParams& p, std::span<const StrikeE4> strikes);

// Quotes for every rung of `ladder`. `fairs` and `sensitivity` are aligned
// with ladder.rungs(); `positions_centi` too (our YES per rung, in hundredths
// of a contract).
//
// Per rung: reservation = fair - skew_per_contract x position -
// ladder_skew_per_contract x ladder_net (positions per contract, the skew
// rounded toward zero to a whole bps); bid = reservation - half rounded
// down to the tick, ask = reservation + half rounded up. Then, across the
// ladder, every adjustment moves a quote away from the market, never
// toward it:
//   - no quote crosses the book (bid < best ask, ask > best bid);
//   - bids never rise with the strike, asks never rise with the strike
//     (a harder rung's bid is lowered, an easier rung's ask is raised).
// With bid < ask on every rung, that means no bid on a harder rung is ever
// at or above an ask on an easier one: our quotes cannot contradict each
// other (core/consistency.h).
std::vector<TargetQuote> make_quotes(const Ladder& ladder, std::span<const StrikeFair> fairs,
                                     std::span<const Price> sensitivity,
                                     std::span<const SizeCenti> positions_centi,
                                     SizeCenti ladder_net_centi, const QuoterConfig& cfg);

// How far the market is from `fair`, as far as the book shows it. With both
// sides, |fair - mid|. With only a bid, the mid can be no lower than the
// bid, so the gap is how far the bid is above fair (0 if it is below).
// With only an ask, how far the ask is below fair. With neither, 0: no
// evidence of disagreement.
struct MarketGap {
    Price gap = 0;
    std::optional<Price> mid;  // both sides only
    std::optional<Price> bid;
    std::optional<Price> ask;
};
MarketGap market_gap(const OrderBook& book, Price fair);

}  // namespace mm
