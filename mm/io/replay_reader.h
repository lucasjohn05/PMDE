#pragma once

#include <cstdint>
#include <istream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "core/events.h"
#include "core/types.h"

namespace mm::io {

// What a PMDE session line says about the market it belongs to.
struct RungMeta {
    std::string market;
    std::string event;
    std::string strike_type;  // "greater" for every KXAAAGASD rung
    StrikeE4 strike = 0;      // from "floor"
    TimeMs open_ms = 0;
};

// One line of opens/sessions/<series>/<event>.jsonl (docs/contract.md).
struct SessionRecord {
    RungMeta rung;
    MarketEvent event;
    std::int64_t seq = 0;
    TimeMs recv_ms = 0;
    bool venue_ts = false;  // the line had Kalshi's ts_ms; else ts is the fallback
};

struct ParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Parses one session line. `ts_fallback` is the Kalshi-clock time given to
// a line with no ts_ms of its own (snapshots, stale markers). Any line
// carrying a "stale" reason becomes a BookStale, whatever its type: PMDE
// marks the book untrusted after it, and so does the replay. Throws
// ParseError on a malformed line.
SessionRecord parse_session_line(std::string_view line, TimeMs ts_fallback);

// Reads a session file line by line. Lines without ts_ms are timed on
// Kalshi's clock by the offset between ts_ms and recv_ms on the most recent
// line that has both (open-questions Q8), so a snapshot after a reconnect
// is not stamped with this host's skewed clock.
class SessionReader {
  public:
    explicit SessionReader(std::istream& in) : in_(in) {}

    // The next record, or nullopt at the end. Blank lines are skipped. A
    // malformed line throws ParseError naming its line number.
    std::optional<SessionRecord> next();

    std::size_t line() const { return line_; }

  private:
    std::istream& in_;
    std::size_t line_ = 0;
    std::optional<TimeMs> skew_;  // ts_ms - recv_ms on the last line with both
    std::string buf_;
};

// One trade as GET /markets/trades returns it, one JSON object per line
// (analysis/fetch_trades.py writes these). Throws ParseError.
Trade parse_trade_line(std::string_view line);

// Reads every trade in a JSONL file and sorts them by time. The file is
// expected oldest first (GET /markets/trades pages newest first; the
// fetcher reverses them), and trades with the same time, which are the
// fills of one taker order, keep their file order.
std::vector<Trade> read_trades(std::istream& in);

}  // namespace mm::io

namespace mm::io {

// One event of a replay, with the rung's metadata for book events.
struct ReplayItem {
    MarketEvent event;
    std::optional<RungMeta> rung;  // set for session (book) lines, not for trades
};

// Merges one session file with the trades of the same markets into one
// stream. Book events keep their file order (the subscription's seq
// order); each trade goes in just before the first book event with a
// later time, so a trade is seen against the book as it stood when it
// printed.
class ReplaySource {
  public:
    ReplaySource(SessionReader& session, std::vector<Trade> trades)
        : session_(session), trades_(std::move(trades)) {}

    std::optional<ReplayItem> next();

  private:
    SessionReader& session_;
    std::vector<Trade> trades_;
    std::size_t next_trade_ = 0;
    std::optional<SessionRecord> pending_;
    bool session_done_ = false;
};

}  // namespace mm::io
