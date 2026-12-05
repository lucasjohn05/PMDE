#pragma once

#include <optional>
#include <string>

#include "core/orders.h"
#include "core/types.h"

namespace mm {

struct RiskLimits {
    Contracts max_order_size = 10;
    // |position + every open order that would add to it| per strike.
    Contracts max_position_per_strike = 25;
    // |ladder net YES + every open order that would add to it|.
    Contracts max_net_exposure = 50;
    // Stop when P&L after fees, marked to liquidation value, is this far
    // below zero ($25 by default).
    Money daily_loss_cap = 25 * 10000;
    Price min_price = kTick;
    Price max_price = kMaxPrice - kTick;
};

// Everything a check needs, gathered by the caller at the moment of the
// order.
struct RiskView {
    bool killed = false;
    bool book_trusted = false;
    // Hundredths of a contract (fills can be fractional).
    SizeCenti position_centi = 0;         // ours, this market
    SizeCenti open_same_side_centi = 0;   // our open orders, this market, this side
    SizeCenti ladder_net_centi = 0;       // ours, whole ladder
    SizeCenti open_side_total_centi = 0;  // our open orders, whole ladder, this side
    Money pnl = 0;                        // after fees, marked to liquidation
};

enum class RiskReject {
    kKilled,
    kStaleBook,
    kPrice,
    kSize,
    kStrikePosition,
    kNetExposure,
    kDailyLoss,
};

const char* to_string(RiskReject r);

// The pre-send check. Every order goes through it; nothing but --dry-run
// (which sends nothing) skips it. nullopt means the order may be sent.
std::optional<RiskReject> check_order(const PlaceOrder& o, const RiskView& v,
                                      const RiskLimits& limits);

// Whether the daily loss cap has been hit: the strategy kills itself.
bool loss_cap_hit(Money pnl, const RiskLimits& limits);

}  // namespace mm
