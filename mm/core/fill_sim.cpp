#include "core/fill_sim.h"

#include <algorithm>

namespace mm {

void FillSim::place(const PlaceOrder& o, TimeMs ts) {
    orders_.push_back({o, o.size, ts + cfg_.latency_ms, -1, false});
}

void FillSim::cancel(const CancelOrder& c, TimeMs ts) {
    for (auto& o : orders_) {
        if (o.order.client_id == c.client_id && o.cancel_at < 0) {
            o.cancel_at = ts + cfg_.latency_ms;
        }
    }
}

std::vector<ExecReport> FillSim::advance(TimeMs ts) {
    std::vector<ExecReport> out;
    for (auto& o : orders_) {
        if (!o.acked && o.live_at <= ts && (o.cancel_at < 0 || o.live_at < o.cancel_at)) {
            o.acked = true;
            out.push_back(
                exec_report(ExecKind::kAck, o.order.client_id, o.order.market, o.live_at));
        }
    }
    for (auto it = orders_.begin(); it != orders_.end();) {
        if (it->cancel_at >= 0 && it->cancel_at <= ts) {
            out.push_back(exec_report(ExecKind::kCancelAck, it->order.client_id, it->order.market,
                                      it->cancel_at));
            it = orders_.erase(it);
        } else {
            ++it;
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const ExecReport& a, const ExecReport& b) { return a.ts < b.ts; });
    return out;
}

bool FillSim::crosses(const SimOrder& o, const Trade& t) const {
    // A taker selling YES hits resting bids; one buying YES lifts asks.
    if (o.order.side == Side::kBuy) {
        if (t.taker != TakerSide::kSellYes) {
            return false;
        }
        return cfg_.queue == QueueModel::kFrontOfQueue ? t.yes_price <= o.order.price
                                                       : t.yes_price < o.order.price;
    }
    if (t.taker != TakerSide::kBuyYes) {
        return false;
    }
    return cfg_.queue == QueueModel::kFrontOfQueue ? t.yes_price >= o.order.price
                                                   : t.yes_price > o.order.price;
}

std::vector<ExecReport> FillSim::on_trade(const Trade& t) {
    std::vector<ExecReport> out = advance(t.ts);
    // Whole contracts only: our orders are whole, and a fractional print
    // fills the whole part.
    auto available = static_cast<Contracts>(std::min<SizeCenti>(t.count / 100, kMaxFeeContracts));
    for (auto it = orders_.begin(); it != orders_.end() && available > 0;) {
        SimOrder& o = *it;
        if (o.order.market != t.market || o.live_at > t.ts || !crosses(o, t)) {
            ++it;
            continue;
        }
        const Contracts n = std::min(o.remaining, available);
        available -= n;
        o.remaining -= n;
        ExecReport r = exec_report(ExecKind::kFill, o.order.client_id, o.order.market, t.ts);
        r.side = o.order.side;
        r.price = o.order.price;
        r.size = n;
        r.maker = true;
        r.fee = maker_fee(fees_, n, o.order.price);
        out.push_back(r);
        if (o.remaining == 0) {
            it = orders_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

}  // namespace mm
