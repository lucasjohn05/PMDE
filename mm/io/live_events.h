#pragma once

// What the I/O threads hand the strategy thread in mm_live, through one
// BoundedQueue<LiveEvent>.

#include <cstdint>
#include <string>
#include <variant>

#include "core/events.h"
#include "core/orders.h"
#include "io/bounded_queue.h"
#include "io/kalshi_ws_parse.h"

namespace mm::io {

// A websocket feed connected (up) or was lost (down).
struct FeedStatus {
    std::string feed;  // "market" or "user"
    bool up = false;
    std::string reason;
    std::uint64_t drops = 0;  // messages dropped so far on this feed
    TimeMs ts = 0;
};

// The outcome of one REST call by the order sender. Acks carry Kalshi's
// order id, which cancels need.
struct SenderReport {
    ExecReport report;
    std::string order_id;
    // An ack's fill_count from the create response: what an
    // immediate-or-cancel order took (mm_alert). 0 for a resting order.
    SizeCenti filled = 0;
};

// The sender could not tell whether an order reached the exchange. The
// strategy must stop: it no longer knows what rests.
struct SenderFatal {
    std::string reason;
    TimeMs ts = 0;
};

using LiveEvent =
    std::variant<MarketEvent, WsFill, WsUserOrder, FeedStatus, SenderReport, SenderFatal>;
using LiveQueue = BoundedQueue<LiveEvent>;

}  // namespace mm::io
