#pragma once

// Kalshi's REST API: the read-only calls ladder-mm needs, and order create
// and cancel. A concrete client, no exchange interface (CLAUDE.md).
//
// Order calls throw before touching the network unless the client was
// built with OrderPermission::kAllowOrders. Only mm_live and mm_alert, with --dry-run
// off, builds one that way.
//
// Orders use the V2 endpoints (the legacy /portfolio/orders writes return
// 410): POST /portfolio/events/orders and DELETE
// /portfolio/events/orders/{order_id}?market_ticker=. Field names come
// from docs.kalshi.com. No order has ever been sent from this code; the
// first live one will confirm them (open-questions Q4, Q6, Q9).

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/orders.h"
#include "core/types.h"
#include "io/http.h"
#include "io/kalshi_auth.h"

namespace mm::io {

// Production is the host PMDE has always used; docs.kalshi.com also lists
// external-api.kalshi.com. Demo is from the docs and untested (Q6).
inline constexpr const char* kProductionRestUrl = "https://api.elections.kalshi.com/trade-api/v2";
inline constexpr const char* kDemoRestUrl = "https://external-api.demo.kalshi.co/trade-api/v2";

enum class OrderPermission { kReadOnly, kAllowOrders };

// Kalshi answered with a non-2xx status. `body` is Kalshi's error JSON.
struct RestError : std::runtime_error {
    RestError(long s, std::string b, const std::string& what)
        : std::runtime_error(what), status(s), body(std::move(b)) {}
    long status;
    std::string body;
};

struct Balance {
    Money cash = 0;
};

struct MarketPosition {
    std::string market;
    SizeCenti position = 0;  // + YES, - NO, in hundredths of a contract
};

// One market of an event, as GET /markets returns it.
struct RungInfo {
    std::string ticker;
    std::string event;
    std::string strike_type;
    StrikeE4 strike = 0;  // floor_strike
    std::string status;
    std::string result;  // "yes", "no" or "" before settlement
    TimeMs open_ms = 0;
    TimeMs close_ms = 0;
};

struct OrderAccepted {
    std::string order_id;
    std::string client_order_id;
    SizeCenti filled = 0;
    SizeCenti remaining = 0;
};

// One of our resting orders, from GET /portfolio/orders.
struct RestingOrder {
    std::string order_id;
    std::string client_order_id;
    std::string market;
};

struct CancelAccepted {
    std::string order_id;
    std::string client_order_id;
    SizeCenti reduced_by = 0;
};

TimeMs system_clock_ms();

// Kalshi's client_order_id: 1 to 64 of letters, digits and _-:+=/.
bool valid_client_order_id(const std::string& id);

class KalshiRest {
  public:
    using Clock = std::function<TimeMs()>;

    KalshiRest(std::string base_url, std::optional<Signer> signer, OrderPermission permission,
               Clock clock = system_clock_ms, long timeout_ms = 10000);

    // Public: no credentials needed. Every market of the event.
    std::vector<RungInfo> event_markets(const std::string& event_ticker);
    // GET /events/{ticker}'s "event" object (its markets left out).
    nlohmann::json event(const std::string& event_ticker);
    // GET /series/{ticker}, whole: io/series_fees.h reads it.
    nlohmann::json series(const std::string& series_ticker);
    // Scheduled fee changes of a series, and fee overrides of an event,
    // whole (io/series_fees.h, check_fee_changes).
    nlohmann::json series_fee_changes(const std::string& series_ticker);
    nlohmann::json event_fee_changes(const std::string& event_ticker);

    // Authenticated, read-only.
    Balance balance();
    std::vector<MarketPosition> positions();  // non-zero positions only
    // Our resting orders on an event (status=resting, event_ticker=).
    std::vector<RestingOrder> resting_orders(const std::string& event_ticker);

    // Authenticated, orders. Throw std::logic_error on a read-only client
    // and std::invalid_argument on an order that fails local validation,
    // in both cases before sending anything.
    OrderAccepted create_order(const PlaceOrder& order);
    CancelAccepted cancel_order(const std::string& order_id, const std::string& market);

    // The JSON create_order sends: a resting, post-only limit order.
    static nlohmann::json order_body(const PlaceOrder& order);

    bool orders_allowed() const { return permission_ == OrderPermission::kAllowOrders; }
    // The last create_order response, whole (ioc_probe prints it).
    const nlohmann::json& last_create_response() const { return last_create_; }

  private:
    nlohmann::json call(const std::string& method, const std::string& endpoint, bool sign,
                        const std::string& body = "");
    void require_orders() const;

    std::string base_url_;
    std::string base_path_;  // "/trade-api/v2": signed with each endpoint
    std::optional<Signer> signer_;
    OrderPermission permission_;
    Clock clock_;
    HttpClient http_;
    nlohmann::json last_create_;
};

}  // namespace mm::io
