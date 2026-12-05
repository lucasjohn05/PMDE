#pragma once

#include <string>
#include <vector>

#include "core/events.h"
#include "core/fees.h"
#include "core/orders.h"
#include "core/types.h"

namespace mm {

// Paper trading against recorded trades. The rule: a resting order of ours
// is filled only when a recorded trade prints at or through its price
// (README, "Paper fills"). What "at" means depends on where we would have
// been in the queue, which the recording cannot tell:
enum class QueueModel {
    // A print at our price fills us, up to the print's size: we are
    // assumed to be first in the queue at our price. Optimistic.
    kFrontOfQueue,
    // Only a print strictly through our price fills us: everyone ahead of
    // us at our price must have been filled first. Pessimistic.
    kThroughOnly,
};

struct FillSimConfig {
    // An order rests this long after it is sent, and a cancel takes
    // effect this long after it is sent: until then the order can still
    // fill.
    TimeMs latency_ms = 250;
    QueueModel queue = QueueModel::kFrontOfQueue;
};

// Simulates the exchange's side of our orders: acks, cancel acks, and
// fills against the market's trades. Fills are at our limit price, as a
// maker, and pay the maker fee.
class FillSim {
  public:
    FillSim(FillSimConfig cfg, FeeSchedule fees) : cfg_(cfg), fees_(fees) {}

    void place(const PlaceOrder& o, TimeMs ts);
    void cancel(const CancelOrder& c, TimeMs ts);

    // Acks and cancel acks due at or before ts, in time order.
    std::vector<ExecReport> advance(TimeMs ts);

    // Fills from one market trade (after advancing to its time). A trade's
    // size is shared out between our orders on that market (at most one per
    // side can match a trade, since a trade hits one side).
    std::vector<ExecReport> on_trade(const Trade& t);

    std::size_t resting() const { return orders_.size(); }

  private:
    struct SimOrder {
        PlaceOrder order;
        SizeCenti remaining_centi = 0;
        TimeMs live_at = 0;
        TimeMs cancel_at = -1;  // -1: not cancelled
        bool acked = false;
    };

    bool crosses(const SimOrder& o, const Trade& t) const;

    FillSimConfig cfg_;
    FeeSchedule fees_;
    std::vector<SimOrder> orders_;
};

}  // namespace mm
