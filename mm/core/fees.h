#pragma once

#include "core/types.h"

namespace mm {

// Kalshi's quadratic trading fee (docs/contract.md, "Fees"): per fill,
// rate x multiplier x C x P x (1 - P) dollars, rounded up to the next
// cent (open-questions Q3). Integer arithmetic throughout.
//
// The rates are the fee schedule's constants. Which apply to a series, and
// its multiplier, come from Kalshi's series API at startup
// (io/series_fees.h), never from a config file: a schedule nobody set
// throws when used.
inline constexpr std::int64_t kTakerRatePpm = 70000;  // 0.07
inline constexpr std::int64_t kMakerRatePpm = 17500;  // 0.0175, on series with maker fees

struct FeeSchedule {
    // Parts per million: 70000 is 0.07, 1000000 is a 1x multiplier.
    // -1 is unset.
    std::int64_t taker_rate_ppm = -1;
    std::int64_t maker_rate_ppm = -1;
    std::int64_t multiplier_ppm = -1;

    bool is_set() const {
        return taker_rate_ppm >= 0 && maker_rate_ppm >= 0 && multiplier_ppm >= 0;
    }
};

// fee_type "quadratic": the taker rate times the series multiplier, no
// maker fee. Throws std::invalid_argument on a multiplier outside 0 to 10x
// or one that does not fold into a whole number of ppm.
FeeSchedule quadratic_fees(std::int64_t multiplier_ppm);

// The fee on one fill of `size` hundredths of a contract (Kalshi fills
// fractions; 1 to kMaxFeeSize) at `price`, as Money, a whole number of
// cents. Throws std::invalid_argument on an unset schedule, arguments out
// of range, or a rate times multiplier that is not a whole number of ppm.
inline constexpr SizeCenti kMaxFeeSize = 1'000'000'000'000;  // 10^10 contracts
Money taker_fee(const FeeSchedule& f, SizeCenti size, Price price);
Money maker_fee(const FeeSchedule& f, SizeCenti size, Price price);

}  // namespace mm
