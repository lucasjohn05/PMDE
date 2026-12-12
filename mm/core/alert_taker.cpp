#include "core/alert_taker.h"

#include <algorithm>
#include <type_traits>
#include <variant>

namespace mm {

AlertTaker::AlertTaker(AlertRule rule, RiskLimits limits, std::string order_prefix)
    : rule_(rule), limits_(limits), prefix_(std::move(order_prefix)) {}

bool AlertTaker::add(const AlertSpec& a, const AlertHolding& held) {
    if (alerts_.count(a.key)) {
        return false;
    }
    Live l;
    l.spec = a;
    l.base = held;
    l.done = held.done;
    alerts_.emplace(a.key, std::move(l));
    return true;
}

void AlertTaker::on_market(const MarketEvent& e) {
    const std::string& m = market_of(e);
    OrderBook& b = books_[m];
    std::visit(
        [&b](const auto& ev) {
            using T = std::decay_t<decltype(ev)>;
            if constexpr (std::is_same_v<T, BookSnapshot>) {
                b.apply(ev);
            } else if constexpr (std::is_same_v<T, BookDelta>) {
                b.apply(ev);
            } else if constexpr (std::is_same_v<T, BookStale>) {
                b.mark_stale();
            }
        },
        e);
    ++versions_[m];
    if (b.trusted()) {
        const auto bid = b.best_bid();
        last_bid_[m] = bid ? bid->price : 0;
    }
}

void AlertTaker::on_done(const std::string& client_id, SizeCenti filled, const std::string&) {
    const auto it = orders_.find(client_id);
    if (it == orders_.end()) {
        return;
    }
    it->second.done = true;
    it->second.ack = filled;
}

std::optional<std::string> AlertTaker::on_fill(const std::string& client_id, Price price,
                                               SizeCenti size, Money fee) {
    const auto it = orders_.find(client_id);
    if (it == orders_.end()) {
        return std::nullopt;
    }
    Order& o = it->second;
    o.fills += size;
    o.cost += static_cast<Money>(price) * size / 100;
    o.fees += fee;
    return o.alert;
}

TimeMs AlertTaker::t0(const Live& a) const {
    return std::max(a.spec.recv_ms, a.spec.open_ms) + rule_.delay_ms;
}

TimeMs AlertTaker::t1(const Live& a) const {
    const TimeMs end = t0(a) + rule_.window_ms;
    return a.spec.close_ms > 0 ? std::min(end, a.spec.close_ms) : end;
}

SizeCenti AlertTaker::filled(const Live& a) const {
    SizeCenti f = a.base.filled_centi;
    for (const auto& id : a.orders) {
        const Order& o = orders_.at(id);
        f += std::max(o.ack, o.fills);
    }
    return f;
}

SizeCenti AlertTaker::in_flight(const Live& a) const {
    SizeCenti n = 0;
    for (const auto& id : a.orders) {
        const Order& o = orders_.at(id);
        if (!o.done) {
            n += std::max<SizeCenti>(0, o.size - o.fills);
        }
    }
    return n;
}

Money AlertTaker::pnl(const std::string& today) const {
    Money p = 0;
    for (const auto& [key, a] : alerts_) {
        if (a.spec.day != today) {
            continue;
        }
        Money cost = a.base.cost, fees = a.base.fees;
        for (const auto& id : a.orders) {
            const Order& o = orders_.at(id);
            // A create response's fills not yet seen as fills are priced at
            // the limit, the most they can have cost.
            const SizeCenti unseen = std::max<SizeCenti>(0, o.ack - o.fills);
            cost += o.cost + static_cast<Money>(rule_.limit) * unseen / 100;
            fees += o.fees;
        }
        const auto bid = last_bid_.find(a.spec.market);
        const Money value =
            bid == last_bid_.end() ? 0 : static_cast<Money>(bid->second) * filled(a) / 100;
        p += value - cost - fees;
    }
    return p;
}

RiskView AlertTaker::view(const Live& a, const std::string& today) const {
    RiskView v;
    v.killed = killed(today);
    const auto b = books_.find(a.spec.market);
    v.book_trusted = b != books_.end() && b->second.trusted();
    v.position_centi = filled(a);
    v.open_same_side_centi = in_flight(a);
    for (const auto& [key, other] : alerts_) {
        // Every alert position held counts toward the net and gross limits.
        v.ladder_net_centi += filled(other);
        v.open_side_total_centi += in_flight(other);
    }
    v.gross_centi = v.ladder_net_centi + v.open_side_total_centi;
    v.pnl = pnl(today);
    return v;
}

AlertStep AlertTaker::poll(TimeMs now, const std::string& today, bool can_send) {
    AlertStep out;
    if (!killed(today) && loss_cap_hit(pnl(today), limits_)) {
        kill(today);
        out.notes.push_back(
            {now, "killed", "", "daily loss cap: P&L " + std::to_string(pnl(today))});
    }
    const SizeCenti want = static_cast<SizeCenti>(rule_.size) * 100;
    for (auto& [key, a] : alerts_) {
        if (a.done) {
            continue;
        }
        const SizeCenti have = filled(a);
        const SizeCenti flying = in_flight(a);
        if (flying == 0 && (now >= t1(a) || want - have < 100)) {
            a.done = true;
            out.notes.push_back({now, "done", key,
                                 "filled " + std::to_string(have) + " centi-contracts" +
                                     (now >= t1(a) ? ", window over" : "")});
            continue;
        }
        if (now < t0(a) || now >= t1(a) || !can_send || killed(today) || flying > 0) {
            continue;
        }
        const auto b = books_.find(a.spec.market);
        if (b == books_.end() || !b->second.trusted()) {
            continue;
        }
        const auto ask = b->second.best_ask();
        if (!ask || ask->price > rule_.limit) {
            continue;
        }
        const std::uint64_t version = versions_[a.spec.market];
        if (version == a.book_version_tried) {
            continue;  // this book was tried; wait for it to change
        }
        PlaceOrder o;
        o.client_id = prefix_ + "-" + std::to_string(++next_);
        o.market = a.spec.market;
        o.side = Side::kBuy;
        o.price = rule_.limit;
        o.size = static_cast<Contracts>((want - have) / 100);
        o.take = true;
        if (const auto rej = check_order(o, view(a, today), limits_)) {
            const std::string why = to_string(*rej);
            if (why != a.last_reject) {
                out.notes.push_back({now, "risk_reject", key, why});
                a.last_reject = why;
            }
            continue;
        }
        a.last_reject.clear();
        a.book_version_tried = version;
        Order ord;
        ord.alert = key;
        ord.size = static_cast<SizeCenti>(o.size) * 100;
        orders_.emplace(o.client_id, ord);
        a.orders.push_back(o.client_id);
        out.notes.push_back({now, "order", key,
                             o.client_id + ": buy " + std::to_string(o.size) + " @ " +
                                 std::to_string(o.price) + " IOC, best ask " +
                                 std::to_string(ask->price)});
        out.orders.push_back(std::move(o));
    }
    return out;
}

std::vector<std::string> AlertTaker::markets_wanted(TimeMs now) const {
    std::vector<std::string> out;
    for (const auto& [key, a] : alerts_) {
        // Subscribed a minute early, so the book is synced at T.
        if (!a.done && now >= t0(a) - 60 * 1000 && now < t1(a)) {
            out.push_back(a.spec.market);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::map<std::string, AlertHolding> AlertTaker::holdings() const {
    std::map<std::string, AlertHolding> out;
    for (const auto& [key, a] : alerts_) {
        AlertHolding h = a.base;
        for (const auto& id : a.orders) {
            const Order& o = orders_.at(id);
            h.filled_centi += std::max(o.ack, o.fills);
            h.cost += o.cost;
            h.fees += o.fees;
        }
        h.done = a.done;
        out[key] = h;
    }
    return out;
}

const AlertSpec* AlertTaker::alert(const std::string& key) const {
    const auto it = alerts_.find(key);
    return it == alerts_.end() ? nullptr : &it->second.spec;
}

const OrderBook* AlertTaker::book(const std::string& market) const {
    const auto it = books_.find(market);
    return it == books_.end() ? nullptr : &it->second;
}

std::vector<SimFill> simulate_take(const OrderBook& book, const PlaceOrder& o,
                                   const FeeSchedule& fees) {
    std::vector<SimFill> out;
    SizeCenti left = static_cast<SizeCenti>(o.size) * 100;
    for (const Quote& q : book.asks()) {
        if (left <= 0 || q.price > o.price) {
            break;
        }
        const SizeCenti n = std::min(left, q.size);
        out.push_back({q.price, n, taker_fee(fees, n, q.price)});
        left -= n;
    }
    return out;
}

}  // namespace mm
