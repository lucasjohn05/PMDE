#pragma once

// The alert strategy, live (mm_alert): on a De Haan alert for a state,
// buy YES on its "Large increase" bucket for the next day, as a taker,
// at or under a limit, for a window after the alert; hold to settlement.
// Same rule as the paper strategy (gas/docs/alert-strategy.md) except the
// size, 10 contracts: registered separately as "alert-live"
// (docs/alert-live.md).
//
// No I/O, no clocks, no threads (CLAUDE.md): the app feeds it alerts,
// book events, our order outcomes and the time, and sends what it asks.
// Every order passes core/risk's check_order first; the daily loss cap
// stops new orders for the rest of the New York day.
//
// Orders are immediate-or-cancel (PlaceOrder::take): each takes what is
// at or under the limit at that moment and never rests. One order per
// alert is in flight at a time. An order's filled size is the larger of
// what its create response reported and the fills seen for it, so a
// response arriving before its fills (or the reverse) is never counted
// twice, and never lets the alert buy more than its size.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/book.h"
#include "core/events.h"
#include "core/fees.h"
#include "core/orders.h"
#include "core/risk.h"

namespace mm {

struct AlertRule {
    Price limit = 8000;                 // 80c
    Contracts size = 10;                // contracts per alert
    TimeMs delay_ms = 2000;             // T = max(alert received, market open) + this
    TimeMs window_ms = 60 * 60 * 1000;  // takes from T for this long, or to the close
};

// One alert to trade: the first for its state and day.
struct AlertSpec {
    std::string key;     // "IN-2026-12-11": state and day X
    std::string market;  // KXAAAGASCDIN-26DEC12-LI
    std::string day;     // New York date it counts against for the loss cap
    TimeMs recv_ms = 0;
    TimeMs open_ms = 0;
    TimeMs close_ms = 0;
};

// Something the app logs.
struct AlertNote {
    TimeMs t = 0;
    std::string kind;  // order, risk_reject, done, killed
    std::string alert;
    std::string detail;
};

struct AlertStep {
    std::vector<PlaceOrder> orders;
    std::vector<AlertNote> notes;
};

// What an alert holds: restored from the app's state file at startup.
struct AlertHolding {
    SizeCenti filled_centi = 0;
    Money cost = 0;  // sum of price x size, in Money
    Money fees = 0;
    bool done = false;
};

class AlertTaker {
  public:
    AlertTaker(AlertRule rule, RiskLimits limits, std::string order_prefix);

    // A new alert. Returns false (and ignores it) if its key is known.
    bool add(const AlertSpec& a, const AlertHolding& held = {});

    void on_market(const MarketEvent& e);

    // The create response for one of our orders: `filled` is what it
    // reported as filled. A reject has filled 0. Either ends the order.
    void on_done(const std::string& client_id, SizeCenti filled, const std::string& reject = "");
    // One fill of ours. Returns the alert it belongs to, or nullopt for a
    // fill that is not ours (not one of this run's orders).
    std::optional<std::string> on_fill(const std::string& client_id, Price price, SizeCenti size,
                                       Money fee);

    // What to do at `now`, a time on `today` (the New York date):
    // orders to send, and notes. `can_send` false (our fill feed down)
    // sends nothing.
    AlertStep poll(TimeMs now, const std::string& today, bool can_send);

    // Today's P&L after fees, marked to liquidation (YES bid, 0 with no
    // bid) on the alerts of `today`.
    Money pnl(const std::string& today) const;
    bool killed(const std::string& today) const { return killed_day_ == today; }
    void kill(const std::string& today) { killed_day_ = today; }

    // The markets that need a book now (an alert in its window).
    std::vector<std::string> markets_wanted(TimeMs now) const;
    std::map<std::string, AlertHolding> holdings() const;
    const AlertSpec* alert(const std::string& key) const;
    // The book of a market, or null if none was seen (a dry run takes from it).
    const OrderBook* book(const std::string& market) const;

  private:
    struct Order {
        std::string alert;
        SizeCenti size = 0;   // asked
        SizeCenti ack = 0;    // filled per the create response
        SizeCenti fills = 0;  // filled per the fills seen
        bool done = false;    // the create response came back
        Money cost = 0, fees = 0;
    };
    struct Live {
        AlertSpec spec;
        AlertHolding base;  // restored
        std::vector<std::string> orders;
        std::uint64_t book_version_tried = 0;  // the book an empty IOC was sent on
        std::string last_reject;
        bool done = false;
    };
    TimeMs t0(const Live& a) const;
    TimeMs t1(const Live& a) const;
    SizeCenti filled(const Live& a) const;
    SizeCenti in_flight(const Live& a) const;
    RiskView view(const Live& a, const std::string& today) const;

    const AlertRule rule_;
    const RiskLimits limits_;
    const std::string prefix_;
    std::map<std::string, Live> alerts_;
    std::map<std::string, Order> orders_;  // by client id
    std::map<std::string, OrderBook> books_;
    std::map<std::string, std::uint64_t> versions_;
    std::map<std::string, Price> last_bid_;
    std::string killed_day_;
    int next_ = 0;
};

// A dry run's stand-in for an immediate-or-cancel buy: the YES asks at or
// under the order's price, cheapest first, up to its size, each level a
// fill with Kalshi's taker fee. Nothing rests.
struct SimFill {
    Price price = 0;
    SizeCenti size = 0;
    Money fee = 0;
};
std::vector<SimFill> simulate_take(const OrderBook& book, const PlaceOrder& o,
                                   const FeeSchedule& fees);

}  // namespace mm
