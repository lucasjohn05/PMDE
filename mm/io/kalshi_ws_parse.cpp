#include "io/kalshi_ws_parse.h"

#include <nlohmann/json.hpp>

#include "core/strike.h"

namespace mm::io {

using json = nlohmann::json;

namespace {

const json& field(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) {
        throw WsParseError(std::string("missing ") + key);
    }
    return *it;
}

std::string str(const json& j, const char* key) {
    const json& v = field(j, key);
    if (!v.is_string()) {
        throw WsParseError(std::string(key) + " is not a string");
    }
    return v.get<std::string>();
}

std::string opt_str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

Price price(const json& j, const char* key) {
    if (auto p = parse_price_dollars(str(j, key))) {
        return *p;
    }
    throw WsParseError(std::string("bad price in ") + key);
}

SizeCenti count(const json& j, const char* key) {
    if (auto c = parse_count_centi(str(j, key))) {
        return *c;
    }
    throw WsParseError(std::string("bad count in ") + key);
}

// ts_ms in the message, else the envelope's sending_ts_ms, else receipt.
TimeMs time_of(const json& msg, const json& env, TimeMs recv_ms) {
    for (const auto* j : {&msg, &env}) {
        for (const char* key : {"ts_ms", "sending_ts_ms"}) {
            const auto it = j->find(key);
            if (it != j->end() && it->is_number_integer()) {
                return it->get<TimeMs>();
            }
        }
    }
    return recv_ms;
}

std::vector<Level> levels(const json& msg, const char* key) {
    std::vector<Level> out;
    const auto it = msg.find(key);
    if (it == msg.end()) {
        return out;  // that side is empty
    }
    for (const json& pair : *it) {
        if (!pair.is_array() || pair.size() != 2 || !pair[0].is_string() || !pair[1].is_string()) {
            throw WsParseError(std::string("bad level in ") + key);
        }
        const auto p = parse_price_dollars(pair[0].get<std::string>());
        const auto s = parse_count_centi(pair[1].get<std::string>());
        if (!p || !s || *s < 0) {
            throw WsParseError(std::string("bad level in ") + key);
        }
        if (*s > 0) {
            out.push_back({*p, *s});
        }
    }
    return out;
}

Side book_side(const json& msg) {
    const std::string b = opt_str(msg, "book_side");
    if (b == "bid") {
        return Side::kBuy;
    }
    if (b == "ask") {
        return Side::kSell;
    }
    // outcome_side is the docs' other canonical field: yes is bid.
    const std::string o = opt_str(msg, "outcome_side");
    if (o == "yes") {
        return Side::kBuy;
    }
    if (o == "no") {
        return Side::kSell;
    }
    throw WsParseError("fill without book_side or outcome_side");
}

}  // namespace

std::optional<Money> parse_fee_dollars(const std::string& s) {
    // Split "D.FFFFFF" exactly; micro-dollars, then up to 1e-4 dollars.
    const std::size_t dot = s.find('.');
    const std::string whole = s.substr(0, dot);
    std::string frac = dot == std::string::npos ? "" : s.substr(dot + 1);
    if (whole.empty() || frac.size() > 6 || whole.size() > 9) {
        return std::nullopt;
    }
    for (char c : whole + frac) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    frac.resize(6, '0');
    const std::int64_t micro = std::stoll(whole) * 1'000'000 + std::stoll(frac);
    return micro / 100 + (micro % 100 != 0 ? 1 : 0);
}

WsMessage parse_ws_message(const std::string& text, TimeMs recv_ms) {
    json env;
    try {
        env = json::parse(text);
    } catch (const json::parse_error& e) {
        throw WsParseError(std::string("not JSON: ") + e.what());
    }
    if (!env.is_object()) {
        throw WsParseError("not an object");
    }
    WsMessage m;
    m.type = opt_str(env, "type");
    if (auto it = env.find("sid"); it != env.end() && it->is_number_integer()) {
        m.sid = it->get<std::int64_t>();
    }
    if (auto it = env.find("seq"); it != env.end() && it->is_number_integer()) {
        m.seq = it->get<std::int64_t>();
    }
    const json empty = json::object();
    const auto msg_it = env.find("msg");
    const json& msg = msg_it != env.end() && msg_it->is_object() ? *msg_it : empty;
    try {
        if (m.type == "orderbook_snapshot") {
            BookSnapshot s;
            s.market = str(msg, "market_ticker");
            s.ts = time_of(msg, env, recv_ms);
            s.yes = levels(msg, "yes_dollars_fp");
            s.no = levels(msg, "no_dollars_fp");
            m.body = std::move(s);
        } else if (m.type == "orderbook_delta") {
            BookDelta d;
            d.market = str(msg, "market_ticker");
            d.ts = time_of(msg, env, recv_ms);
            const std::string side = str(msg, "side");
            if (side != "yes" && side != "no") {
                throw WsParseError("bad side " + side);
            }
            d.side = side == "yes" ? BookSide::kYes : BookSide::kNo;
            d.price = price(msg, "price_dollars");
            d.delta = count(msg, "delta_fp");
            m.body = std::move(d);
        } else if (m.type == "trade") {
            Trade t;
            t.market = str(msg, "market_ticker");
            t.yes_price = price(msg, "yes_price_dollars");
            t.count = count(msg, "count_fp");
            const std::string taker = str(msg, "taker_book_side");
            if (taker != "bid" && taker != "ask") {
                throw WsParseError("bad taker_book_side " + taker);
            }
            t.taker = taker == "bid" ? TakerSide::kBuyYes : TakerSide::kSellYes;
            t.ts = time_of(msg, env, recv_ms);
            m.body = std::move(t);
        } else if (m.type == "fill") {
            WsFill f;
            f.trade_id = str(msg, "trade_id");
            f.order_id = str(msg, "order_id");
            f.client_order_id = opt_str(msg, "client_order_id");
            f.market = str(msg, "market_ticker");
            f.side = book_side(msg);
            f.yes_price = price(msg, "yes_price_dollars");
            f.count = count(msg, "count_fp");
            const auto fee = parse_fee_dollars(str(msg, "fee_cost"));
            if (!fee) {
                throw WsParseError("bad fee_cost");
            }
            f.fee = *fee;
            f.is_taker = msg.value("is_taker", false);
            f.ts = time_of(msg, env, recv_ms);
            m.body = std::move(f);
        } else if (m.type == "user_order") {
            WsUserOrder u;
            u.order_id = str(msg, "order_id");
            u.client_order_id = opt_str(msg, "client_order_id");
            u.market = str(msg, "ticker");
            u.status = str(msg, "status");
            if (msg.contains("remaining_count_fp")) {
                u.remaining = count(msg, "remaining_count_fp");
            }
            u.ts = recv_ms;
            if (auto it = msg.find("last_updated_ts_ms"); it != msg.end() && it->is_number()) {
                u.ts = it->get<TimeMs>();
            }
            m.body = std::move(u);
        } else if (m.type == "subscribed") {
            m.channel = opt_str(msg, "channel");
            if (auto it = msg.find("sid"); it != msg.end() && it->is_number_integer()) {
                m.sid = it->get<std::int64_t>();
            }
        } else if (m.type == "error") {
            m.error = msg.dump();
        }
    } catch (const json::exception& e) {
        throw WsParseError(m.type + ": " + e.what());
    } catch (const WsParseError& e) {
        throw WsParseError(m.type + ": " + e.what());
    }
    return m;
}

}  // namespace mm::io
