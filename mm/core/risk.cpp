#include "core/risk.h"

namespace mm {

const char* to_string(RiskReject r) {
    switch (r) {
        case RiskReject::kKilled:
            return "killed";
        case RiskReject::kStaleBook:
            return "stale_book";
        case RiskReject::kPrice:
            return "price";
        case RiskReject::kSize:
            return "size";
        case RiskReject::kStrikePosition:
            return "strike_position";
        case RiskReject::kNetExposure:
            return "net_exposure";
        case RiskReject::kDailyLoss:
            return "daily_loss";
    }
    return "?";
}

bool loss_cap_hit(Money pnl, const RiskLimits& limits) { return pnl <= -limits.daily_loss_cap; }

std::optional<RiskReject> check_order(const PlaceOrder& o, const RiskView& v,
                                      const RiskLimits& limits) {
    if (v.killed) {
        return RiskReject::kKilled;
    }
    if (loss_cap_hit(v.pnl, limits)) {
        return RiskReject::kDailyLoss;
    }
    if (!v.book_trusted) {
        return RiskReject::kStaleBook;
    }
    if (o.price < limits.min_price || o.price > limits.max_price || o.price % kTick != 0) {
        return RiskReject::kPrice;
    }
    if (o.size <= 0 || o.size > limits.max_order_size) {
        return RiskReject::kSize;
    }
    // Worst case: every open order on this side fills, and so does this one.
    const Contracts sign = o.side == Side::kBuy ? 1 : -1;
    const Contracts strike_worst = v.position + sign * (v.open_same_side + o.size);
    if (strike_worst > limits.max_position_per_strike ||
        strike_worst < -limits.max_position_per_strike) {
        return RiskReject::kStrikePosition;
    }
    const Contracts net_worst = v.ladder_net + sign * (v.open_side_total + o.size);
    if (net_worst > limits.max_net_exposure || net_worst < -limits.max_net_exposure) {
        return RiskReject::kNetExposure;
    }
    return std::nullopt;
}

}  // namespace mm
