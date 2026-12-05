#pragma once

#include "core/types.h"

namespace mm {

// Kalshi's quadratic trading fee (docs/contract.md, "Fees"): per order,
// rate x C x P x (1 - P) dollars, rounded up to the next cent, times the
// series' fee multiplier (1 for KXAAAGASD). Integer arithmetic throughout.
struct FeeSchedule {
    // Rates in parts per million: 70000 is 0.07.
    std::int64_t taker_rate_ppm = 70000;
    // Charged on maker fills until Kalshi confirms a quadratic series has
    // no maker fee (open-questions Q2): 0.25 x taker.
    std::int64_t maker_rate_ppm = 17500;
    std::int64_t multiplier_ppm = 1000000;  // at most 1x
};

// Fees are computed for at most this many contracts in one fill, which
// keeps the integer arithmetic inside int64 (and is far past any order
// ladder-mm sends).
inline constexpr Contracts kMaxFeeContracts = 100000;

// The fee on one fill of `contracts` (1 to kMaxFeeContracts) at `price`,
// as Money, a whole number of cents. Throws std::invalid_argument on
// arguments out of range, or a rate times multiplier that is not a whole
// number of ppm.
Money taker_fee(const FeeSchedule& f, Contracts contracts, Price price);
Money maker_fee(const FeeSchedule& f, Contracts contracts, Price price);

}  // namespace mm
