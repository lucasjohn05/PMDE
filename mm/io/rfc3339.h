#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "core/types.h"

namespace mm::io {

// Parses a UTC RFC 3339 time as Kalshi writes it ("2026-12-04T00:45:59.746728Z",
// "2026-12-05T04:59:00Z") into Unix milliseconds, truncating finer digits.
// Only the "Z" zone is accepted: every Kalshi time seen so far is UTC.
std::optional<TimeMs> parse_rfc3339_ms(std::string_view s);

// Formats Unix milliseconds as "2026-12-05T04:59:00.000Z".
std::string format_rfc3339_ms(TimeMs ms);

}  // namespace mm::io
