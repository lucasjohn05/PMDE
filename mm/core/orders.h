#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "core/types.h"

namespace mm {

// Buy or sell YES. Kalshi's V2 order API says the same thing as side "bid"
// (buy YES) or "ask" (sell YES); selling YES flat is buying NO.
enum class Side { kBuy, kSell };

const char* to_string(Side s);

// What the strategy asks the I/O layer to do.
struct PlaceOrder {
    std::string client_id;  // unique per order; the strategy makes them
    std::string market;
    Side side = Side::kBuy;
    Price price = 0;
    Contracts size = 0;
    // Immediate-or-cancel: takes what is at or better than `price` now and
    // never rests (mm_alert). False: a resting, post-only order (mm_live).
    bool take = false;
};

struct CancelOrder {
    std::string client_id;
    std::string market;
};

using Action = std::variant<PlaceOrder, CancelOrder>;

// What comes back about our orders, from the exchange (live) or the fill
// simulator (replay). Identified by our client_id.
enum class ExecKind {
    kAck,           // the order is resting
    kCancelAck,     // the order is gone; nothing more will fill
    kReject,        // the exchange refused the new order: it never rested
    kCancelReject,  // the exchange refused the cancel: the order may still rest
    kFill,          // some or all of it traded
};

struct ExecReport {
    ExecKind kind = ExecKind::kAck;
    std::string client_id;
    std::string market;
    TimeMs ts = 0;
    Side side = Side::kBuy;    // fills
    Price price = 0;           // fills: the price we traded at
    SizeCenti size_centi = 0;  // fills: hundredths of a contract (Kalshi fills fractions)
    bool maker = true;         // fills
    Money fee = 0;             // fills: the fee charged
    std::string reason;        // rejects
};

const char* to_string(ExecKind k);

inline ExecReport exec_report(ExecKind kind, std::string client_id, std::string market, TimeMs ts) {
    ExecReport r;
    r.kind = kind;
    r.client_id = std::move(client_id);
    r.market = std::move(market);
    r.ts = ts;
    return r;
}

// One of our orders, as the order manager knows it.
struct WorkingOrder {
    enum class State { kPendingNew, kLive, kPendingCancel };
    std::string client_id;
    std::string market;
    Side side = Side::kBuy;
    Price price = 0;
    SizeCenti remaining_centi = 0;
    State state = State::kPendingNew;
};

// Our orders by market and side. At most one working order per market and
// side, plus any number still being cancelled. Every order counts toward
// risk exposure until the exchange says it is gone (cancel ack, reject, or
// filled), so a cancel in flight never frees room it has not freed yet.
class OrderManager {
  public:
    explicit OrderManager(std::string id_prefix) : prefix_(std::move(id_prefix)) {}

    // The order resting (or about to) for this market and side, not one
    // being cancelled.
    const WorkingOrder* active(const std::string& market, Side side) const;

    // Whether an order on this market and side is being cancelled.
    bool cancelling(const std::string& market, Side side) const;

    // Records an order about to be sent and returns it, with a fresh id.
    PlaceOrder place(const std::string& market, Side side, Price price, Contracts size);

    // Marks an order as being cancelled and returns the cancel to send;
    // nullopt if it is unknown or already being cancelled.
    std::optional<CancelOrder> cancel(const std::string& client_id);

    // Every order not already being cancelled.
    std::vector<CancelOrder> cancel_all();

    // Applies an execution report. Returns false for an unknown client id
    // (a fill for it still counts in the inventory: see Strategy).
    bool on_exec(const ExecReport& r);

    // Worst-case exposure: what could still trade, in hundredths.
    SizeCenti open_centi(const std::string& market, Side side) const;
    SizeCenti open_centi(Side side) const;

    const std::vector<WorkingOrder>& orders() const { return orders_; }

  private:
    std::string prefix_;
    std::uint64_t next_id_ = 1;
    std::vector<WorkingOrder> orders_;
};

}  // namespace mm
