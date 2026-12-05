#pragma once

#include <istream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "core/fill_sim.h"
#include "core/ladder_model.h"
#include "core/strategy.h"

namespace mm::io {

// A named set of risk limits, and the quote size that goes with them.
struct LimitsProfile {
    RiskLimits limits;
    Contracts quote_size = 0;
};

// config/ladder-mm.json: everything tunable. Missing keys keep the
// defaults in the core structs; unknown keys are errors, so a typo cannot
// silently leave a limit at its default. Risk limits come only from a named
// profile, with every limit spelled out ("risk": {"profile", "profiles"}).
struct Config {
    std::string series = "KXAAAGASD";
    StrategyConfig strategy;     // strategy.risk and quoter.size: the active profile
    std::string limits_profile;  // empty: no config file was read
    std::map<std::string, LimitsProfile> profiles;

    // Makes `name` the active profile. Throws std::invalid_argument if the
    // config has no such profile.
    void use_limits(const std::string& name);
    FillSimConfig fill_sim;
    // Stop quoting this long before the market's close.
    TimeMs stop_before_close_ms = 5 * 60 * 1000;
};

Config load_config(std::istream& in);

// The fair-value mode, weight and own-order handling, for the run line.
nlohmann::json fair_json(const StrategyConfig& s);

// The active limits, for the event log's run line.
nlohmann::json limits_json(const Config& c);

// What the params file says, for the run line (the per-strike detail is in
// the first fair record). `stale`: why it is stale, if it is.
nlohmann::json params_json(const ModelParams& p, const std::optional<std::string>& stale);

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
