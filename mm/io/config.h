#pragma once

#include <istream>
#include <string>
#include <vector>

#include "core/fill_sim.h"
#include "core/ladder_model.h"
#include "core/strategy.h"

namespace mm::io {

// config/ladder-mm.json: everything tunable. Missing keys keep the
// defaults in the core structs; unknown keys are errors, so a typo cannot
// silently leave a limit at its default.
struct Config {
    std::string series = "KXAAAGASD";
    StrategyConfig strategy;
    FillSimConfig fill_sim;
    // Stop quoting this long before the market's close.
    TimeMs stop_before_close_ms = 5 * 60 * 1000;
};

Config load_config(std::istream& in);

// The model params file (docs/model-params.md). Throws on a malformed file
// or params that fail validate().
ModelParams load_params(std::istream& in);

// The config's names for the paper-fill queue models (README, "Paper fills").
QueueModel parse_queue_model(const std::string& name);
const char* to_string(QueueModel q);

// One market from the event's market list (analysis/fetch_trades.py writes
// <event>.markets.json from GET /events/<event>).
struct MarketInfo {
    std::string ticker;
    std::string result;  // "yes", "no", or "" before settlement
    TimeMs close_ms = 0;
};

std::vector<MarketInfo> load_markets(std::istream& in);

}  // namespace mm::io
