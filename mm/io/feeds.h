#pragma once

// The I/O-thread side of mm_live's two websocket feeds: what to do with
// each message, independent of the socket (io/kalshi_ws.h calls these).
//
// MarketFeed (order books and trades) follows PMDE's rule. Every book on a
// connection shares one seq per subscription, so a seq gap, a message
// dropped on a full queue, a bad message or a lost connection breaks every
// book on it. The feed then queues a BookStale for each market (as control
// items, so they always fit), ignores the rest of that session, and asks
// for a new connection, which starts with a snapshot per market. A book is
// never used with a missing delta.
//
// UserFeed (our fills and order updates) never drops: every message is a
// control item. Fills are deduplicated by trade_id.

#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "io/live_events.h"

namespace mm::io {

using Resync = std::function<void(const std::string& reason)>;

class MarketFeed {
  public:
    MarketFeed(std::vector<std::string> markets, LiveQueue& queue, Resync resync,
               TimeMs snapshot_timeout_ms = 15000);

    void on_open(TimeMs now);
    void on_text(const std::string& text, TimeMs now);
    void on_lost(const std::string& reason, TimeMs now);
    void on_tick(TimeMs now);  // the snapshot timeout

    std::uint64_t drops() const;

  private:
    void lose(const std::string& reason, TimeMs now);  // with mu_ held

    const std::vector<std::string> markets_;
    const std::set<std::string> known_;
    LiveQueue& queue_;
    Resync resync_;
    const TimeMs snapshot_timeout_ms_;
    mutable std::mutex mu_;
    bool live_ = false;  // a session is open and its books are good
    TimeMs opened_at_ = 0;
    std::set<std::string> synced_;                   // markets with a snapshot this session
    std::map<std::int64_t, std::int64_t> last_seq_;  // per sid
    std::uint64_t drops_ = 0;
};

class UserFeed {
  public:
    UserFeed(LiveQueue& queue, Resync resync);

    void on_open(TimeMs now);
    void on_text(const std::string& text, TimeMs now);
    void on_lost(const std::string& reason, TimeMs now);

  private:
    LiveQueue& queue_;
    Resync resync_;
    std::mutex mu_;
    bool live_ = false;
    std::set<std::string> seen_trades_;
};

}  // namespace mm::io
