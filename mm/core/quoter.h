#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "core/ladder.h"
#include "core/ladder_model.h"
#include "core/types.h"

namespace mm {

struct QuoterConfig {
    // Half the quoted spread, per rung: max(min_half_spread, k x the model's
    // walk-forward calibration error at the rung's threshold), k being
    // calibration_error_mult. See half_spread().
    Price min_half_spread = kTick;
    double calibration_error_mult = 1.0;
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
// rung has no fair value to quote around (StrikeFair::quotable).
struct TargetQuote {
    std::optional<Price> bid;
    std::optional<Price> ask;
    Contracts size = 0;
    Price fair = 0;
    Price half_spread = 0;
    Price skew = 0;  // reservation - fair
};

// A rung's half-spread, bps: max(min_half_spread, calibration_error_mult x
// its calibration error in bps), the product rounded to nearest.
Price half_spread(const StrikeFair& f, const QuoterConfig& cfg);

// Quotes for every rung of `ladder`. `fairs` is aligned with
// ladder.rungs(); `positions_centi` too (our YES per rung, in hundredths of
// a contract).
//
// Per quotable rung: reservation = fair - skew_per_contract x position -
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

// --- The fair value quoted (docs/decisions.md, D45) -----------------------
//
// kModel quotes the model's probability as the fair value. kMidAnchored
// moves the market's mid toward it by a weight w:
//     fair = mid + w x (model - mid)
// so w = 0 quotes the market's mid and w = 1 the model. The edge check
// (docs/edge-check.md) found the market's opening mid as good as or better
// than the model, and the best w on its live days has an interval that
// includes 0, so by default w = 0: quote the mid, and use the model only
// for which rungs to quote (decisions D46).
enum class FairMode { kModel, kMidAnchored };
const char* to_string(FairMode m);
std::optional<FairMode> fair_mode_from(std::string_view s);

// What a rung's quoted fair value was made from, logged on every quote.
struct FairInputs {
    FairMode mode = FairMode::kModel;
    double weight = 0;         // w; unused by kModel
    Price model = 0;           // the model's fair (StrikeFair::fair)
    std::optional<Price> mid;  // the market's mid (others' orders only); none: not quoted
};

// mid + w x (model - mid), rounded to the nearest bps.
Price anchored_fair(Price mid, Price model, double weight);

// The mid of the book without our own resting orders: `own_bids` and
// `own_asks` (price, remaining size) are taken off the levels they rest
// at, and the best level with anyone else's size left is the best price.
// (bid + ask) / 2, rounded down like market_gap's; nullopt unless both
// sides have someone else's size. Pass empty spans when the book cannot
// contain our orders (a replay: they are simulated).
std::optional<Price> others_mid(const OrderBook& book, std::span<const Quote> own_bids,
                                std::span<const Quote> own_asks);

}  // namespace mm
