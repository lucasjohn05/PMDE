#pragma once

// A series' fees, read from Kalshi at startup, never from a config file.
//
// GET /series/{ticker} gives `fee_type` and `fee_multiplier`. The docs
// (docs.kalshi.com, Get Series, checked 2026-12-05) define fee_type as one
// of:
//   quadratic                        General Trading Fees Table
//   quadratic_with_maker_fees        the same, plus the Maker Fees section
//   quadratic_with_combo_maker_fees  as above with a 0.5 maker multiplier
//   flat                             Specific Trading Fees Table
// Maker fees are described only for the two *_with_*maker_fees types, so a
// "quadratic" series has none. There is no separate maker multiplier field.
// Only "quadratic" is accepted: for the others the docs do not say how
// fee_multiplier combines with the maker rate, and the guess would be ours
// (open-questions Q2). Every gas series, national and state, was
// quadratic x1 on 2026-12-05.
//
// Fees can also change: GET /series/fee_changes lists changes scheduled
// for a series, and GET /events/fee_changes lists overrides layered on one
// event. Trading is refused if either could change the fee before the
// close.

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

#include "core/fees.h"
#include "core/types.h"

namespace mm::io {

struct FeeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct SeriesFees {
    std::string series;
    std::string fee_type;
    std::int64_t multiplier_ppm = 0;
    FeeSchedule schedule;
};

// From GET /series/{ticker}'s response ({"series": {...}}). Throws
// FeeError if fee_type or fee_multiplier is missing or malformed, or
// fee_type is not "quadratic".
SeriesFees series_fees_from_json(const nlohmann::json& response);

// Throws FeeError if a series fee change takes effect between `now` and
// `close_ms` (GET /series/fee_changes: {"series_fee_change_arr": [...]}),
// or the event has any fee override (GET /events/fee_changes:
// {"event_fee_changes": [...]}). A change without a readable time counts
// as taking effect now.
void check_fee_changes(const nlohmann::json& series_changes, const nlohmann::json& event_changes,
                       TimeMs now, TimeMs close_ms);

// "KXAAAGASD: quadratic x1 (taker 0.07 x mult x C x P x (1-P), no maker fee)"
std::string describe(const SeriesFees& f);
nlohmann::json to_json(const SeriesFees& f);

}  // namespace mm::io
