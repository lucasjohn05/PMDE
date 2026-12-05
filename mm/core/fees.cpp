#include "core/fees.h"

#include <stdexcept>

namespace mm {
namespace {

// 128-bit intermediate: rate x size x price x (1 - price) passes 2^63
// for orders of a few thousand contracts.
__extension__ typedef __int128 Wide;

constexpr std::int64_t kMaxMultiplierPpm = 10'000'000;

Money quadratic_fee(std::int64_t rate_ppm, std::int64_t multiplier_ppm, SizeCenti size,
                    Price price) {
    if (rate_ppm < 0 || multiplier_ppm < 0) {
        throw std::invalid_argument(
            "fee: schedule not set (fees come from Kalshi's series API, io/series_fees.h)");
    }
    if (size <= 0 || size > kMaxFeeSize || !valid_price(price)) {
        throw std::invalid_argument("fee: size must be 1..10^12 hundredths and price 0..10000");
    }
    // The multiplier folds into the rate exactly, or the schedule is refused
    // rather than rounded: 0.07 x 1 is 70000 ppm.
    const std::int64_t product = rate_ppm * multiplier_ppm;
    if (rate_ppm > 1'000'000 || multiplier_ppm > kMaxMultiplierPpm || product % 1'000'000 != 0 ||
        product / 1'000'000 > 1'000'000) {
        throw std::invalid_argument(
            "fee: rate x multiplier must be a whole number of ppm, at most 1, with a multiplier "
            "of at most 10x");
    }
    const std::int64_t rate = product / 1'000'000;
    // fee in cents = rate * C * P * (1 - P) * 100 with rate / 10^6,
    // C = size / 10^2 and P = price / 10^4: rate * size * price *
    // (10^4 - price) / 10^14, rounded up.
    const Wide num = Wide{rate} * size * price * (kMaxPrice - price);
    constexpr Wide kDenom = Wide{100'000'000'000'000};
    const Wide cents = num / kDenom + (num % kDenom != 0 ? 1 : 0);
    return static_cast<Money>(cents) * kCent;
}

}  // namespace

FeeSchedule quadratic_fees(std::int64_t multiplier_ppm) {
    const FeeSchedule f{kTakerRatePpm, 0, multiplier_ppm};
    if (multiplier_ppm < 0) {
        throw std::invalid_argument("fee: negative multiplier");
    }
    taker_fee(f, 100, 5000);  // validates the folded rate
    return f;
}

Money taker_fee(const FeeSchedule& f, SizeCenti size, Price price) {
    return quadratic_fee(f.taker_rate_ppm, f.multiplier_ppm, size, price);
}

Money maker_fee(const FeeSchedule& f, SizeCenti size, Price price) {
    return quadratic_fee(f.maker_rate_ppm, f.multiplier_ppm, size, price);
}

}  // namespace mm
