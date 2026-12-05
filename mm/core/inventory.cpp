#include "core/inventory.h"

#include <stdexcept>

namespace mm {
namespace {

// price x size / 100, rounded down (toward the worse value for us).
Money floor_value(Price price, SizeCenti size) {
    const Money v = static_cast<Money>(price) * size;
    return v / 100 - (v % 100 < 0 ? 1 : 0);
}

}  // namespace

void Inventory::apply_fill(const std::string& market, Side side, Price price, SizeCenti size,
                           Money fee) {
    const Money v = static_cast<Money>(price) * size;
    if (v % 100 != 0) {
        throw std::invalid_argument("fill: price x size is not a whole number of 1e-4 dollars");
    }
    Position& p = positions_[market];
    const Money notional = v / 100;
    if (side == Side::kBuy) {
        p.yes_centi += size;
        p.cash -= notional;
        p.bought_centi += size;
    } else {
        p.yes_centi -= size;
        p.cash += notional;
        p.sold_centi += size;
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
        p.cash += p.yes_centi * (kMaxPrice / 100);
    }
    p.yes_centi = 0;
}

const Position& Inventory::position(const std::string& market) const {
    static const Position kFlat;
    auto it = positions_.find(market);
    return it == positions_.end() ? kFlat : it->second;
}

SizeCenti Inventory::ladder_net_centi() const {
    SizeCenti n = 0;
    for (const auto& [market, p] : positions_) {
        n += p.yes_centi;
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
    const std::function<std::optional<Price>(const std::string&, SizeCenti)>& mark) const {
    Money total = 0;
    for (const auto& [market, p] : positions_) {
        total += p.cash - p.fees;
        if (p.yes_centi != 0) {
            const Price m =
                mark(market, p.yes_centi).value_or(p.yes_centi > 0 ? kMinPrice : kMaxPrice);
            total += floor_value(m, p.yes_centi);
        }
    }
    return total;
}

}  // namespace mm
