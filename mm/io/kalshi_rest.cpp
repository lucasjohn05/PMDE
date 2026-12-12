#include "io/kalshi_rest.h"

#include <cctype>
#include <chrono>
#include <cstdio>

#include "core/strike.h"
#include "io/rfc3339.h"

namespace mm::io {

using json = nlohmann::json;

namespace {

std::string url_encode(const std::string& s) {
    std::string out;
    for (const char c : s) {
        const auto ch = static_cast<unsigned char>(c);
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out += static_cast<char>(ch);
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", ch);
            out += buf;
        }
    }
    return out;
}

// A contract count Kalshi sends as a fixed-point string ("5.00") or, in
// some fields, a number. Missing means 0.
SizeCenti centi(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        return 0;
    }
    const std::string text = it->is_string() ? it->get<std::string>() : it->dump();
    if (auto v = parse_count_centi(text)) {
        return *v;
    }
    throw std::runtime_error(std::string("Kalshi: bad count in ") + key + ": " + text);
}

std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

TimeMs time_ms(const json& j, const char* key) { return parse_rfc3339_ms(str(j, key)).value_or(0); }

std::string dollars(Price p) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%d.%04d", p / kMaxPrice, p % kMaxPrice);
    return buf;
}

}  // namespace

TimeMs system_clock_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool valid_client_order_id(const std::string& id) {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    for (const char c : id) {
        const auto ch = static_cast<unsigned char>(c);
        if (!std::isalnum(ch) &&
            std::string_view("_-:+=/").find(static_cast<char>(ch)) == std::string_view::npos) {
            return false;
        }
    }
    return true;
}

KalshiRest::KalshiRest(std::string base_url, std::optional<Signer> signer,
                       OrderPermission permission, Clock clock, long timeout_ms)
    : base_url_(std::move(base_url)),
      signer_(std::move(signer)),
      permission_(permission),
      clock_(std::move(clock)),
      http_(timeout_ms) {
    while (!base_url_.empty() && base_url_.back() == '/') {
        base_url_.pop_back();
    }
    const std::size_t scheme = base_url_.find("://");
    const std::size_t path =
        scheme == std::string::npos ? std::string::npos : base_url_.find('/', scheme + 3);
    if (path == std::string::npos) {
        throw std::invalid_argument("Kalshi base URL needs a path, like .../trade-api/v2");
    }
    base_path_ = base_url_.substr(path);
}

json KalshiRest::call(const std::string& method, const std::string& endpoint, bool sign,
                      const std::string& body) {
    Headers headers;
    if (sign) {
        if (!signer_) {
            throw std::runtime_error(
                "no Kalshi credentials: set KALSHI_KEY_ID and KALSHI_KEY_PATH");
        }
        headers = signer_->headers(clock_(), method, base_path_ + endpoint);
    }
    const HttpResponse r = http_.send(method, base_url_ + endpoint, headers, body);
    const std::string what = method + " " + endpoint.substr(0, endpoint.find('?'));
    if (r.status < 200 || r.status >= 300) {
        throw RestError(r.status, r.body,
                        what + ": HTTP " + std::to_string(r.status) + " " + r.body.substr(0, 300));
    }
    if (r.body.empty()) {
        return json::object();
    }
    try {
        return json::parse(r.body);
    } catch (const json::parse_error&) {
        throw RestError(r.status, r.body, what + ": response is not JSON");
    }
}

std::vector<RungInfo> KalshiRest::event_markets(const std::string& event_ticker) {
    std::vector<RungInfo> out;
    std::string cursor;
    do {
        std::string q = "/markets?limit=1000&event_ticker=" + url_encode(event_ticker);
        if (!cursor.empty()) {
            q += "&cursor=" + url_encode(cursor);
        }
        const json page = call("GET", q, false);
        for (const json& m : page.value("markets", json::array())) {
            RungInfo r;
            r.ticker = str(m, "ticker");
            r.event = str(m, "event_ticker");
            r.strike_type = str(m, "strike_type");
            r.status = str(m, "status");
            r.result = str(m, "result");
            r.open_ms = time_ms(m, "open_time");
            r.close_ms = time_ms(m, "close_time");
            if (auto f = m.find("floor_strike"); f != m.end() && f->is_number()) {
                // The shortest decimal that round-trips ("3.455"), parsed
                // exactly: no floating-point strike.
                const auto strike = parse_strike_e4(f->dump());
                if (!strike) {
                    throw std::runtime_error("Kalshi: bad floor_strike " + f->dump() + " on " +
                                             r.ticker);
                }
                r.strike = *strike;
            }
            out.push_back(std::move(r));
        }
        cursor = str(page, "cursor");
    } while (!cursor.empty());
    return out;
}

Balance KalshiRest::balance() {
    const json j = call("GET", "/portfolio/balance", true);
    return {j.at("balance").get<Money>() * kCent};
}

std::vector<MarketPosition> KalshiRest::positions() {
    std::vector<MarketPosition> out;
    std::string cursor;
    do {
        std::string q = "/portfolio/positions?limit=1000";
        if (!cursor.empty()) {
            q += "&cursor=" + url_encode(cursor);
        }
        const json page = call("GET", q, true);
        for (const json& p : page.value("market_positions", json::array())) {
            MarketPosition m{str(p, "ticker"), centi(p, "position_fp")};
            if (m.position != 0) {
                out.push_back(std::move(m));
            }
        }
        cursor = str(page, "cursor");
    } while (!cursor.empty());
    return out;
}

json KalshiRest::event(const std::string& event_ticker) {
    json page = call("GET", "/events/" + url_encode(event_ticker), false);
    json e = page.value("event", json::object());
    e.erase("markets");
    return e;
}

json KalshiRest::series(const std::string& series_ticker) {
    return call("GET", "/series/" + url_encode(series_ticker), false);
}

json KalshiRest::series_fee_changes(const std::string& series_ticker) {
    return call("GET", "/series/fee_changes?series_ticker=" + url_encode(series_ticker), false);
}

json KalshiRest::event_fee_changes(const std::string& event_ticker) {
    return call("GET", "/events/fee_changes?limit=1000&event_ticker=" + url_encode(event_ticker),
                false);
}

std::vector<RestingOrder> KalshiRest::resting_orders(const std::string& event_ticker) {
    std::vector<RestingOrder> out;
    std::string cursor;
    do {
        std::string q =
            "/portfolio/orders?status=resting&limit=1000&event_ticker=" + url_encode(event_ticker);
        if (!cursor.empty()) {
            q += "&cursor=" + url_encode(cursor);
        }
        const json page = call("GET", q, true);
        for (const json& o : page.value("orders", json::array())) {
            out.push_back({str(o, "order_id"), str(o, "client_order_id"), str(o, "ticker")});
        }
        cursor = str(page, "cursor");
    } while (!cursor.empty());
    return out;
}

json KalshiRest::order_body(const PlaceOrder& o) {
    json j = {{"ticker", o.market},
              {"client_order_id", o.client_id},
              {"side", o.side == Side::kBuy ? "bid" : "ask"},
              {"count", std::to_string(o.size) + ".00"},
              {"price", dollars(o.price)},
              // Required by POST /portfolio/events/orders (Q17: a create
              // without it was refused with HTTP 400 missing_parameters).
              // taker_at_cross cancels the incoming order if it would trade
              // with one of ours; a resting order of ours is never touched.
              {"self_trade_prevention_type", "taker_at_cross"}};
    if (o.take) {
        // Takes what is there now; the rest is cancelled, never rests
        // (open-questions Q17: unconfirmed by a live response).
        j["time_in_force"] = "immediate_or_cancel";
    } else {
        j["time_in_force"] = "good_till_canceled";
        j["post_only"] = true;
    }
    return j;
}

void KalshiRest::require_orders() const {
    if (permission_ != OrderPermission::kAllowOrders) {
        throw std::logic_error("Kalshi orders are disabled: this client is read-only");
    }
}

OrderAccepted KalshiRest::create_order(const PlaceOrder& o) {
    require_orders();
    if (!valid_client_order_id(o.client_id)) {
        throw std::invalid_argument("bad client_order_id \"" + o.client_id + "\"");
    }
    if (o.market.empty() || o.size <= 0 || o.price < kTick || o.price > kMaxPrice - kTick ||
        o.price % kTick != 0) {
        throw std::invalid_argument("order fails local validation: " + o.market + " " +
                                    std::to_string(o.size) + " @ " + std::to_string(o.price));
    }
    const json j = call("POST", "/portfolio/events/orders", true, order_body(o).dump());
    last_create_ = j;
    return {str(j, "order_id"), str(j, "client_order_id"), centi(j, "fill_count"),
            centi(j, "remaining_count")};
}

CancelAccepted KalshiRest::cancel_order(const std::string& order_id, const std::string& market) {
    require_orders();
    if (order_id.empty() || market.empty()) {
        throw std::invalid_argument("cancel needs an order id and a market");
    }
    const json j = call(
        "DELETE",
        "/portfolio/events/orders/" + url_encode(order_id) + "?market_ticker=" + url_encode(market),
        true);
    return {str(j, "order_id"), str(j, "client_order_id"), centi(j, "reduced_by")};
}

}  // namespace mm::io
