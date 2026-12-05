#pragma once

// The strategy thread of mm_live: everything between the LiveQueue and
// the Strategy, kept out of main() so tests can drive it event by event.
//
// --dry-run (the default) builds no sender: every order goes to the same
// fill simulator mm_replay uses, fed by the live trade feed, so a dry-run
// day is a paper-trading day and nothing can reach the exchange. Live, it:
//   - sends the Strategy's orders and cancels through `send` (OrderSender);
//     every order has passed core/risk inside the Strategy just before;
//   - maps our client ids to Kalshi's order ids (from acks and user_order
//     messages); a cancel for an order whose id is not known yet waits
//     until it is;
//   - starts halted, and halts whenever the user feed (our fills) is down.
//     When it comes back, positions are compared with Kalshi's (REST):
//     equal resumes, different kills;
//   - cancels any resting order of ours it does not know about (one whose
//     create timed out);
//   - kills on a kill file, a signal, the market's close, or a sender that
//     lost track of an order, then waits for the cancels to land.
//
// Times: `now` is the local clock. What reaches the Strategy and the log
// is on Kalshi's clock, estimated as now plus the offset seen in the
// latest market data (trades and deltas carry Kalshi's ts_ms).

#include <atomic>
#include <functional>
#include <map>
#include <optional>
#include <string>

#include "core/fill_sim.h"
#include "core/strategy.h"
#include "io/live_events.h"
#include "io/order_sender.h"
#include "log/event_log.h"

namespace mm::app {

struct LiveConfig {
    bool dry_run = true;
    std::string kill_file;  // its existence kills; empty for none
    FillSimConfig sim;      // dry run
    FeeSchedule fees;       // the series' (io/series_fees.h): dry-run fills, live fee checks
    TimeMs close_ms = 0;    // kill at the market's close; 0 for none
    TimeMs cancel_wait_ms = 10000;
    TimeMs reconcile_retry_ms = 10000;
    std::string order_prefix;  // our client ids start with this
};

class LiveLoop {
  public:
    using Send = std::function<void(io::SendAction)>;
    // Our positions on the ladder's markets, from Kalshi; throws on failure.
    using Positions = std::function<std::map<std::string, SizeCenti>()>;

    LiveLoop(Strategy& strategy, log::EventLog& log, LiveConfig cfg, Send send,
             Positions positions);

    void start(TimeMs now);
    void handle(const io::LiveEvent& e, TimeMs now);
    void tick(TimeMs now);

    // Any thread (the signal path): kill at the next tick.
    void request_kill() { kill_requested_ = true; }

    // Killed, and every order is gone or cancel_wait_ms has passed.
    bool finished(TimeMs now) const;

  private:
    void execute(const Output& out, TimeMs now);
    void exec(const ExecReport& r, TimeMs now);
    void kill(TimeMs now, const std::string& reason);
    void learn(const std::string& client_id, const std::string& order_id);
    void reconcile(TimeMs now);
    void log_line(nlohmann::json j) { log_.write(j); }

    Strategy& s_;
    log::EventLog& log_;
    const LiveConfig cfg_;
    Send send_;
    Positions positions_;
    std::optional<FillSim> sim_;
    std::map<std::string, std::string> order_ids_;   // client id -> Kalshi order id
    std::map<std::string, std::string> client_ids_;  // Kalshi order id -> client id
    std::map<std::string, CancelOrder> deferred_;    // cancels waiting for an order id
    std::atomic<bool> kill_requested_{false};
    TimeMs killed_at_ = 0;
    TimeMs offset_ = 0;  // Kalshi's clock minus ours, from market data
    bool user_up_ = false;
    bool reconciled_ = false;
    TimeMs last_reconcile_ = 0;
};

}  // namespace mm::app
