#include "core/fees.h"

#include <stdexcept>

namespace mm {
namespace {

Money quadratic_fee(std::int64_t rate_ppm, std::int64_t multiplier_ppm, Contracts contracts,
                    Price price) {
    if (contracts <= 0 || contracts > kMaxFeeContracts || !valid_price(price)) {
        throw std::invalid_argument("fee: contracts must be 1..100000 and price 0..10000");
    }
    // The multiplier folds into the rate exactly, or the schedule is refused
    // rather than rounded: 0.07 x 1 is 70000 ppm.
    const std::int64_t product = rate_ppm * multiplier_ppm;
    if (rate_ppm < 0 || rate_ppm > 1'000'000 || multiplier_ppm < 0 || multiplier_ppm > 1'000'000 ||
        product % 1'000'000 != 0) {
        throw std::invalid_argument("fee: rate x multiplier must be a whole number of ppm");
    }
    const std::int64_t rate = product / 1'000'000;
    // fee in cents = rate * C * P * (1 - P) * 100 with P = price / 10^4 and
    // rate / 10^6, which is rate * C * price * (10^4 - price) / 10^12.
    // With rate <= 10^6 (100%) and C <= 10^5 the product is at most
    // 10^6 * 10^5 * 2.5 * 10^7 = 2.5 * 10^18, inside int64.
    const std::int64_t num = rate * contracts * price * (kMaxPrice - price);
    constexpr std::int64_t kDenom = 1'000'000'000'000;
    const std::int64_t cents = num / kDenom + (num % kDenom != 0 ? 1 : 0);
    return cents * kCent;
}

}  // namespace

Money taker_fee(const FeeSchedule& f, Contracts contracts, Price price) {
    return quadratic_fee(f.taker_rate_ppm, f.multiplier_ppm, contracts, price);
}

Money maker_fee(const FeeSchedule& f, Contracts contracts, Price price) {
    return quadratic_fee(f.maker_rate_ppm, f.multiplier_ppm, contracts, price);
}

}  // namespace mm
