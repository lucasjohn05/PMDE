#include "core/orders.h"

#include <algorithm>

namespace mm {

const char* to_string(Side s) { return s == Side::kBuy ? "buy" : "sell"; }

const char* to_string(ExecKind k) {
    switch (k) {
        case ExecKind::kAck:
            return "ack";
        case ExecKind::kCancelAck:
            return "cancel_ack";
        case ExecKind::kReject:
            return "reject";
        case ExecKind::kCancelReject:
            return "cancel_reject";
        case ExecKind::kFill:
            return "fill";
    }
    return "?";
}

const WorkingOrder* OrderManager::active(const std::string& market, Side side) const {
    for (const auto& o : orders_) {
        if (o.market == market && o.side == side &&
            o.state != WorkingOrder::State::kPendingCancel) {
            return &o;
        }
    }
    return nullptr;
}

bool OrderManager::cancelling(const std::string& market, Side side) const {
    for (const auto& o : orders_) {
        if (o.market == market && o.side == side &&
            o.state == WorkingOrder::State::kPendingCancel) {
            return true;
        }
    }
    return false;
}

PlaceOrder OrderManager::place(const std::string& market, Side side, Price price, Contracts size) {
    PlaceOrder p{prefix_ + "-" + std::to_string(next_id_++), market, side, price, size};
    orders_.push_back({p.client_id, market, side, price, SizeCenti{size} * 100,
                       WorkingOrder::State::kPendingNew});
    return p;
}

std::optional<CancelOrder> OrderManager::cancel(const std::string& client_id) {
    for (auto& o : orders_) {
        if (o.client_id == client_id) {
            if (o.state == WorkingOrder::State::kPendingCancel) {
                return std::nullopt;
            }
            o.state = WorkingOrder::State::kPendingCancel;
            return CancelOrder{o.client_id, o.market};
        }
    }
    return std::nullopt;
}

std::vector<CancelOrder> OrderManager::cancel_all() {
    std::vector<CancelOrder> out;
    for (auto& o : orders_) {
        if (o.state != WorkingOrder::State::kPendingCancel) {
            o.state = WorkingOrder::State::kPendingCancel;
            out.push_back({o.client_id, o.market});
        }
    }
    return out;
}

bool OrderManager::on_exec(const ExecReport& r) {
    auto it = std::find_if(orders_.begin(), orders_.end(),
                           [&](const WorkingOrder& o) { return o.client_id == r.client_id; });
    if (it == orders_.end()) {
        return false;
    }
    switch (r.kind) {
        case ExecKind::kAck:
            if (it->state == WorkingOrder::State::kPendingNew) {
                it->state = WorkingOrder::State::kLive;
            }
            break;
        case ExecKind::kFill:
            it->remaining_centi -= std::min(it->remaining_centi, r.size_centi);
            if (it->remaining_centi == 0) {
                orders_.erase(it);
            }
            break;
        case ExecKind::kCancelAck:
            orders_.erase(it);
            break;
        case ExecKind::kReject:
            orders_.erase(it);
            break;
        case ExecKind::kCancelReject:
            // The order may still rest (or have filled meanwhile): keep it
            // counted, and let the next requote cancel it again.
            it->state = WorkingOrder::State::kLive;
            break;
    }
    return true;
}

SizeCenti OrderManager::open_centi(const std::string& market, Side side) const {
    SizeCenti n = 0;
    for (const auto& o : orders_) {
        if (o.market == market && o.side == side) {
            n += o.remaining_centi;
        }
    }
    return n;
}

SizeCenti OrderManager::open_centi(Side side) const {
    SizeCenti n = 0;
    for (const auto& o : orders_) {
        if (o.side == side) {
            n += o.remaining_centi;
        }
    }
    return n;
}

}  // namespace mm
