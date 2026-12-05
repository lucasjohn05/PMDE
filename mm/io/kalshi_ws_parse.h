#pragma once

// Kalshi websocket messages to core types. Pure functions: io/kalshi_ws.h
// moves the bytes; this decides what they mean.
//
// Formats (docs.kalshi.com/websockets, checked 2026-12-05; the order book
// ones are also what PMDE has parsed live since 2026-10):
//   {"type": "orderbook_snapshot", "sid": 1, "seq": 1, "msg": {"market_ticker",
//     "yes_dollars_fp": [["0.4300", "747.10"], ...], "no_dollars_fp": [...]}}
//     (a side's key is missing when that side is empty)
//   {"type": "orderbook_delta", "sid", "seq", "msg": {"market_ticker",
//     "price_dollars", "delta_fp", "side": "yes"|"no", "ts_ms"?}}
//   {"type": "trade", "sid", "seq", "msg": {"market_ticker", "yes_price_dollars",
//     "count_fp", "taker_book_side": "bid"|"ask", "ts_ms"}}
//   {"type": "fill", "sid", "msg": {"trade_id", "order_id", "client_order_id"?,
//     "market_ticker", "is_taker", "book_side": "bid"|"ask", "yes_price_dollars",
//     "count_fp", "fee_cost": "0.010000", "ts_ms"}}
//   {"type": "user_order", "sid", "msg": {"order_id", "client_order_id", "ticker",
//     "status": "resting"|"canceled"|"executed", "remaining_count_fp", ...}}
//   {"type": "subscribed", "id", "msg": {"channel", "sid"}}
//   {"type": "error", "id", "msg": {"code", "msg"}}
// No-side book prices are NO prices (we never send use_yes_price), as in
// core/events.h.

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>

#include "core/events.h"
#include "core/orders.h"
#include "core/types.h"

namespace mm::io {

struct WsParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One of our fills, from the `fill` channel.
struct WsFill {
    std::string trade_id;
    std::string order_id;
    std::string client_order_id;  // may be empty
    std::string market;
    Side side = Side::kBuy;  // book_side bid: we bought YES
    Price yes_price = 0;
    SizeCenti count = 0;
    Money fee = 0;  // fee_cost, rounded up to 1e-4 dollars
    bool is_taker = false;
    TimeMs ts = 0;
};

// A change to one of our orders, from the `user_orders` channel.
struct WsUserOrder {
    std::string order_id;
    std::string client_order_id;
    std::string market;
    std::string status;  // resting, canceled, executed, unknown
    SizeCenti remaining = 0;
    TimeMs ts = 0;
};

struct WsMessage {
    std::string type;
    std::int64_t sid = 0;
    std::optional<std::int64_t> seq;
    std::variant<std::monostate, BookSnapshot, BookDelta, Trade, WsFill, WsUserOrder> body;
    std::string channel;  // subscribed
    std::string error;    // error: Kalshi's code and message
};

// Parses one message. Times come from the message (ts_ms, then
// sending_ts_ms), else `recv_ms`. Throws WsParseError on anything
// malformed in a message type it knows; unknown types parse with an empty
// body.
WsMessage parse_ws_message(const std::string& text, TimeMs recv_ms);

// A fixed-point dollar amount with up to six decimals ("0.010000") as
// Money, rounded up (fees: never understate one).
std::optional<Money> parse_fee_dollars(const std::string& s);

}  // namespace mm::io
