#include "core/strike.h"

#include <cstdint>
#include <limits>

namespace mm {
namespace {

// Parses "[-]digits[.digits]" into an integer scaled by 10^decimals, with
// at most `decimals` fractional digits. Rejects anything else, and values
// past `max_abs`.
std::optional<std::int64_t> parse_fixed(std::string_view s, int decimals, std::int64_t max_abs,
                                        bool allow_negative) {
    bool negative = false;
    if (!s.empty() && s.front() == '-') {
        if (!allow_negative) {
            return std::nullopt;
        }
        negative = true;
        s.remove_prefix(1);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    int frac_digits = -1;  // -1 until the point is seen
    bool any_digit = false;
    for (char c : s) {
        if (c == '.') {
            if (frac_digits >= 0) {
                return std::nullopt;
            }
            frac_digits = 0;
            continue;
        }
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        if (frac_digits >= 0 && ++frac_digits > decimals) {
            return std::nullopt;
        }
        value = value * 10 + (c - '0');
        any_digit = true;
        if (value > max_abs) {
            return std::nullopt;
        }
    }
    if (!any_digit) {
        return std::nullopt;
    }
    for (int i = frac_digits < 0 ? 0 : frac_digits; i < decimals; ++i) {
        value *= 10;
    }
    if (value > max_abs) {
        return std::nullopt;
    }
    return negative ? -value : value;
}

}  // namespace

std::optional<StrikeE4> parse_strike_e4(std::string_view s) {
    auto v = parse_fixed(s, 4, std::numeric_limits<StrikeE4>::max(), false);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<StrikeE4>(*v);
}

std::optional<Price> parse_price_dollars(std::string_view s) {
    auto v = parse_fixed(s, 4, kMaxPrice, false);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<Price>(*v);
}

std::optional<SizeCenti> parse_count_centi(std::string_view s) {
    return parse_fixed(s, 2, std::int64_t{1} << 50, true);
}

}  // namespace mm
