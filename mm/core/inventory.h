#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>

#include "core/orders.h"
#include "core/types.h"

namespace mm {

// Our position in one market: signed YES contracts (negative is short YES,
// which on Kalshi is long NO), and the cash and fees that got us there.
// Holding NO bought at 10000 - p is the same P&L as short YES sold at p, so
// one signed number is enough.
struct Position {
    Contracts yes = 0;
    Money cash = 0;  // received for sales minus paid for buys, and settlements
    Money fees = 0;
    Contracts bought = 0;
    Contracts sold = 0;
};

class Inventory {
  public:
    void apply_fill(const std::string& market, Side side, Price price, Contracts size, Money fee);

    // Settles a market: a YES contract pays 10000, a NO pays nothing.
    void settle(const std::string& market, bool yes);

    const Position& position(const std::string& market) const;
    const std::map<std::string, Position>& positions() const { return positions_; }

    // Net YES contracts across the ladder. Every rung pays when V is high,
    // so this is the ladder's directional exposure to the settlement value.
    Contracts ladder_net() const;

    Money fees() const;

    // P&L after fees, with each open position valued by `mark` (bps per
    // contract; nullopt means value it at 0 for longs and 10000 for shorts,
    // the worst case).
    Money pnl(const std::function<std::optional<Price>(const std::string&, Contracts)>& mark) const;

  private:
    std::map<std::string, Position> positions_;
};

}  // namespace mm
