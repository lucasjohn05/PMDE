#pragma once

#include <cstdint>

namespace mm {

// A price is an integer number of basis points of a dollar, 0 to 10000,
// the unit PMDE records. A YES contract pays 10000 bps if it settles Yes.
// Floating point never holds a price: the probability model's output is
// converted to bps at its edge (ladder_model.h).
using Price = std::int32_t;

inline constexpr Price kMinPrice = 0;
inline constexpr Price kMaxPrice = 10000;

// Kalshi's gas ladder trades on a 1-cent grid (price_level_structure
// linear_cent; docs/contract.md).
inline constexpr Price kTick = 100;

constexpr bool valid_price(Price p) { return p >= kMinPrice && p <= kMaxPrice; }

// The NO side of a YES price: buying NO at 10000 - p is selling YES at p.
constexpr Price complement(Price p) { return kMaxPrice - p; }

// Hundredths of a contract, as Kalshi reports sizes (count_fp has two
// decimals): the market's sizes, and our fills and positions, since Kalshi
// fills fractions even of whole-contract orders (decisions D30).
using SizeCenti = std::int64_t;

// Our order sizes, and risk limits: whole contracts.
using Contracts = std::int32_t;

// Money in ten-thousandths of a dollar. A Price times Contracts is Money
// with no conversion (10 contracts at 4100 bps cost 41000, $4.10), and a
// Price on the 1c tick times SizeCenti is Money x 100 exactly (0.37
// contracts at 4100 bps cost 1517, $0.1517).
using Money = std::int64_t;

inline constexpr Money kCent = 100;

// A time is Unix milliseconds on Kalshi's clock, carried by the events.
// core never reads a clock.
using TimeMs = std::int64_t;

// A strike in ten-thousandths of a dollar: "3.4850" is 34850. AAA's value
// has four decimals, so strikes and the settlement value are both exact.
using StrikeE4 = std::int32_t;

}  // namespace mm
