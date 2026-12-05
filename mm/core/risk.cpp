#include "core/risk.h"

#include <algorithm>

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
        case RiskReject::kGrossExposure:
            return "gross_exposure";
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
    // All in hundredths of a contract.
    const SizeCenti sign = o.side == Side::kBuy ? 1 : -1;
    const SizeCenti order = SizeCenti{o.size} * 100;
    const SizeCenti strike_max = SizeCenti{limits.max_position_per_strike} * 100;
    const SizeCenti strike_worst = v.position_centi + sign * (v.open_same_side_centi + order);
    if (strike_worst > strike_max || strike_worst < -strike_max) {
        return RiskReject::kStrikePosition;
    }
    const SizeCenti net_max = SizeCenti{limits.max_net_exposure} * 100;
    const SizeCenti net_worst = v.ladder_net_centi + sign * (v.open_side_total_centi + order);
    if (net_worst > net_max || net_worst < -net_max) {
        return RiskReject::kNetExposure;
    }
    if (limits.max_gross_contracts &&
        v.gross_centi + order > SizeCenti{*limits.max_gross_contracts} * 100) {
        return RiskReject::kGrossExposure;
    }
    return std::nullopt;
}

Money worst_case_collateral(const RiskLimits& limits, std::size_t strikes) {
    const Money per_contract = std::max<Money>(limits.max_price, kMaxPrice - limits.min_price);
    Money contracts = static_cast<Money>(strikes) * limits.max_position_per_strike +
                      Money{2} * limits.max_net_exposure;
    if (limits.max_gross_contracts) {
        contracts = std::min<Money>(contracts, *limits.max_gross_contracts);
    }
    return contracts * per_contract;  // bps x contracts = 1e-4 dollars
}

}  // namespace mm
