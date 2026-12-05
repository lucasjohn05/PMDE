#pragma once

#include <optional>
#include <string_view>

#include "core/types.h"

namespace mm {

// Parses a strike written in dollars, as Kalshi and PMDE write it ("3.485",
// "3.4850", "3"), into ten-thousandths of a dollar, exactly: no floating
// point. At most four decimals; nullopt for anything else.
std::optional<StrikeE4> parse_strike_e4(std::string_view s);

// Parses a fixed-point dollar price ("0.4100", "0.41", "1") into bps,
// exactly. At most four decimals, 0 to 1 dollar.
std::optional<Price> parse_price_dollars(std::string_view s);

// Parses a fixed-point contract count ("1013.00", "5", "0.5") into
// hundredths of a contract. At most two decimals; may be negative (deltas).
std::optional<SizeCenti> parse_count_centi(std::string_view s);

}  // namespace mm
