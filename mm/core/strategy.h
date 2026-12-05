#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "core/consistency.h"
#include "core/events.h"
#include "core/fees.h"
#include "core/inventory.h"
#include "core/ladder.h"
#include "core/ladder_model.h"
#include "core/orders.h"
#include "core/quoter.h"
#include "core/risk.h"

namespace mm {

struct StrategyConfig {
    QuoterConfig quoter;
    RiskLimits risk;
    // From Kalshi's series API (io/series_fees.h). The Strategy refuses an
    // unset schedule.
    FeeSchedule fees;
    // Replace a resting order only when its target price moves at least
    // this far. One tick: any change.
    Price replace_threshold = kTick;
    // Client order ids are "<prefix>-<n>". Live runs make the prefix unique
    // per run, so ids never repeat across restarts.
    std::string order_prefix = "mm";
    // Stop quoting (and cancel everything) at this time, e.g. a few minutes
    // before the close. nullopt: never.
    std::optional<TimeMs> stop_quoting_at;
    // Do not quote a rung whose fair value is further than this from the
    // market (market_gap in core/quoter.h): there the model and the
    // market disagree, and our fills come from those who are right
    // (docs/findings-26dec05.md). 15c by default.
    Price max_fair_market_gap = 1500;
    // The fair value quoted (core/quoter.h, FairMode): by default the
    // market's mid moved a fifth of the way to the model. The gap guard
    // above always compares the model's own fair with the market, so it
    // skips the same rungs in either mode.
    FairMode fair_mode = FairMode::kMidAnchored;
    double mid_weight = 0.2;
    // Whether the books carry our own resting orders, which the anchor mid
    // must not include. Live: yes, as far as we know (open-questions Q16).
    // A replay: no, its orders are simulated.
    bool book_has_own_orders = false;
};

// --- What the strategy logs (log/event_log.h writes these as JSONL) ------

struct FairLog {  // a new fair value for every rung, on new params or rungs
    TimeMs ts;
    std::string event;
    std::vector<std::string> markets;
    std::vector<StrikeFair> fairs;
    std::vector<Price> half_spreads;
};
struct TopLog {  // a rung's best bid or ask changed (or its trust)
    TimeMs ts;
    std::string market;
    std::optional<Price> bid, ask;
    SizeCenti bid_size, ask_size;
    bool trusted;
};
struct QuoteLog {  // our target on a rung changed
    TimeMs ts;
    std::string market;
    TargetQuote target;
    FairInputs inputs;  // what target.fair was made from
};
struct PlaceLog {
    TimeMs ts;
    PlaceOrder order;
};
struct CancelLog {
    TimeMs ts;
    CancelOrder cancel;
};
struct ExecLog {  // acks, cancel acks, rejects and fills
    ExecReport report;
    SizeCenti position_after_centi;  // our position in that market after, in hundredths
};
struct RiskRejectLog {
    TimeMs ts;
    PlaceOrder order;
    RiskReject reason;
};
struct KillLog {
    TimeMs ts;
    std::string reason;
};
struct SkipLog {  // a rung stopped (skipping) or restarted quoting on the fair-market gap
    TimeMs ts;
    std::string market;
    StrikeE4 strike;
    bool skipping;
    Price fair;
    MarketGap book;  // the book the gap was measured on
    Price threshold;
};
struct HaltLog {  // quoting paused (halted) or resumed
    TimeMs ts;
    bool halted;
    std::string reason;
};
struct SettleLog {
    TimeMs ts;
    std::string market;
    bool yes;
    SizeCenti position_centi;  // settled, in hundredths
};
struct ViolationLog {
    ViolationEpisode episode;
};

using LogRecord = std::variant<FairLog, TopLog, QuoteLog, PlaceLog, CancelLog, ExecLog,
                               RiskRejectLog, KillLog, HaltLog, SkipLog, SettleLog, ViolationLog>;

struct Output {
    std::vector<Action> actions;
    std::vector<LogRecord> logs;
    void append(Output&& o);
};

// The market maker. A deterministic function of the events it is given:
// market data, model params, reports on our orders, and the time those
// carry. It never reads a clock and performs no I/O; it returns the orders
// to send and cancel, and what to log. mm_replay and mm_live drive the same
// object.
//
// After anything that can change a quote (a book change, new params, a
// fill, an ack), it recomputes the target quotes for the whole ladder and
// diffs them against our resting orders. Every new order passes the risk
// check first; one that fails is logged and not sent.
class Strategy {
  public:
    explicit Strategy(StrategyConfig cfg);

    // Adds a rung (a market paying on V > strike). Rungs seen in market
    // data must be added before their events; the replay and live drivers
    // add them from the recording or the market list.
    Output add_rung(TimeMs ts, const std::string& market, StrikeE4 strike);

    Output on_params(TimeMs ts, const ModelParams& p);
    Output on_market(const MarketEvent& e);
    Output on_exec(const ExecReport& r);
    Output on_time(TimeMs ts);  // checks stop_quoting_at

    // Cancels everything and stops quoting for good: the kill switch, the
    // daily loss cap, or the end of the session.
    Output kill(TimeMs ts, const std::string& reason);

    // Pauses quoting: cancels everything and places nothing until resume.
    // Unlike kill it is temporary: mm_live halts while it cannot see its
    // fills (the user feed is down) and resumes once positions reconcile.
    Output halt(TimeMs ts, const std::string& reason);
    Output resume(TimeMs ts);
    bool halted() const { return halted_; }

    Output settle(TimeMs ts, const std::string& market, bool yes);

    const Ladder& ladder() const { return ladder_; }
    const Inventory& inventory() const { return inventory_; }
    const OrderManager& orders() const { return orders_; }
    bool killed() const { return killed_; }

    // P&L after fees, open positions marked to liquidation value: a long at
    // the best bid, a short at the best ask; at 0 or 10000 (the worst case)
    // without a trusted book.
    Money pnl() const;

  private:
    Output requote(TimeMs ts);
    void reprice(TimeMs ts, Output& out);  // fair values for the current rungs
    void place(TimeMs ts, std::size_t rung, Side side, Price price, Contracts size, Output& out);
    // The quoted fair value's inputs for a rung; in kMidAnchored mode, the
    // market mid without our own orders (nullopt: no two-sided market).
    FairInputs fair_inputs(std::size_t rung) const;
    RiskView risk_view(const std::string& market, Side side) const;
    void log_top(TimeMs ts, std::size_t rung, Output& out);

    StrategyConfig cfg_;
    Ladder ladder_;
    Inventory inventory_;
    OrderManager orders_;
    ViolationTracker violations_;
    std::optional<ModelParams> params_;
    std::vector<StrikeFair> fairs_;  // aligned with ladder_.rungs()
    std::map<std::string, TopLog> last_top_;
    std::map<std::string, TargetQuote> last_target_;
    std::set<std::string> skipping_;  // rungs not quoted on the fair-market gap
    std::map<std::pair<std::string, Side>, RiskReject>
        last_reject_;  // logged once per run of rejects
    bool killed_ = false;
    bool halted_ = false;
    bool stopped_ = false;
    TimeMs last_ts_ = 0;
};

}  // namespace mm
