#pragma once

#include <nlohmann/json.hpp>
#include <ostream>

#include "core/strategy.h"
#include "log/jsonl_writer.h"

namespace mm::log {

// One JSON object per strategy log record. Every object has "t" (Unix ms,
// Kalshi's clock) and "kind"; prices are bps, sizes contracts (ours) or
// hundredths of a contract (the market's, fields ending in _centi), money
// in ten-thousandths of a dollar (fields ending in _e4). docs/event-log.md
// lists every kind.
nlohmann::json to_json(const LogRecord& r);

// Writes every record of a strategy Output.
class EventLog {
  public:
    explicit EventLog(std::ostream& out) : w_(out) {}

    void write(const Output& o) {
        for (const auto& r : o.logs) {
            w_.write(to_json(r));
        }
    }
    void write(const nlohmann::json& j) { w_.write(j); }

  private:
    JsonlWriter w_;
};

}  // namespace mm::log
