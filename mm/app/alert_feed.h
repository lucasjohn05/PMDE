#pragma once

// mm_alert's inputs and state, kept out of main() so tests can reach them:
// the alerts the gas listener logs, the bucket market each one trades, New
// York dates, and the state file that carries what each alert holds across
// restarts.

#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "core/alert_taker.h"

namespace mm::app {

// One traded-rule alert from a line of the gas listener's posts.jsonl
// (gas/paper/alerts.py, post_record): a live post (not backlog, not a
// reply), one entry of its "alerts" (state-name alerts only; the shadow
// variant is not traded).
struct AlertCandidate {
    std::string key;    // "IN-2026-12-11"
    std::string state;  // "IN"
    std::string day_x;  // "2026-12-11": New York date of the post going public
    TimeMs recv_ms = 0;
};

std::vector<AlertCandidate> parse_post(const nlohmann::json& post);

// The "Large increase" bucket of day X + 1: KXAAAGASCDIN-26DEC12-LI.
// Throws std::invalid_argument on a malformed day.
std::string li_market(const std::string& state, const std::string& day_x);
// The event of a market ticker: everything before its last dash.
std::string event_of_market(const std::string& market);

// The New York date (YYYY-MM-DD) of a UTC time, by the US rule since 2007:
// daylight time from the second Sunday of March, 2:00 local, to the first
// Sunday of November, 2:00 local.
std::string ny_date(TimeMs utc_ms);

// The state file: each alert's spec and holding, and the day the loss cap
// stopped. Written whole after every change.
struct AlertState {
    std::map<std::string, std::pair<AlertSpec, AlertHolding>> alerts;
    std::string killed_day;
};
nlohmann::json to_json(const AlertState& s);
AlertState alert_state_from_json(const nlohmann::json& j);

}  // namespace mm::app
