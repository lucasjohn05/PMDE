#include "core/inventory.h"

namespace mm {

void Inventory::apply_fill(const std::string& market, Side side, Price price, Contracts size,
                           Money fee) {
    Position& p = positions_[market];
    const Money notional = static_cast<Money>(price) * size;
    if (side == Side::kBuy) {
        p.yes += size;
        p.cash -= notional;
        p.bought += size;
    } else {
        p.yes -= size;
        p.cash += notional;
        p.sold += size;
    }
    p.fees += fee;
}

void Inventory::settle(const std::string& market, bool yes) {
    auto it = positions_.find(market);
    if (it == positions_.end()) {
        return;
    }
    Position& p = it->second;
    if (yes) {
        p.cash += static_cast<Money>(p.yes) * kMaxPrice;
    }
    p.yes = 0;
}

const Position& Inventory::position(const std::string& market) const {
    static const Position kFlat;
    auto it = positions_.find(market);
    return it == positions_.end() ? kFlat : it->second;
}

Contracts Inventory::ladder_net() const {
    Contracts n = 0;
    for (const auto& [market, p] : positions_) {
        n += p.yes;
    }
    return n;
}

Money Inventory::fees() const {
    Money f = 0;
    for (const auto& [market, p] : positions_) {
        f += p.fees;
    }
    return f;
}

Money Inventory::pnl(
    const std::function<std::optional<Price>(const std::string&, Contracts)>& mark) const {
    Money total = 0;
    for (const auto& [market, p] : positions_) {
        total += p.cash - p.fees;
        if (p.yes != 0) {
            const Price m = mark(market, p.yes).value_or(p.yes > 0 ? kMinPrice : kMaxPrice);
            total += static_cast<Money>(m) * p.yes;
        }
    }
    return total;
}

}  // namespace mm
