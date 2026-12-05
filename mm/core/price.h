#pragma once

#include <cstdint>

namespace mm {

// A price is an integer number of basis points of a dollar: 0 to 10000,
// the same unit PMDE records. A YES contract pays 10000 bps if it settles
// Yes. Floating point never holds a price; the probability model's output
// is converted to bps at its edge (ladder_model).
using Price = std::int32_t;

inline constexpr Price kMinPrice = 0;
inline constexpr Price kMaxPrice = 10000;

constexpr bool valid_price(Price p) { return p >= kMinPrice && p <= kMaxPrice; }

// The NO side of a YES price: buying NO at 10000 - p is selling YES at p.
constexpr Price complement(Price p) { return kMaxPrice - p; }

}  // namespace mm
