#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>

#include "core/orders.h"
#include "core/types.h"

namespace mm {

// Our position in one market: signed YES, in hundredths of a contract
// (negative is short YES, which on Kalshi is long NO; Kalshi fills
// fractions even of whole-contract orders), and the cash and fees that got
// us there.
// Holding NO bought at 10000 - p is the same P&L as short YES sold at p, so
// one signed number is enough.
struct Position {
    SizeCenti yes_centi = 0;
    Money cash = 0;  // received for sales minus paid for buys, and settlements
    Money fees = 0;
    SizeCenti bought_centi = 0;
    SizeCenti sold_centi = 0;
};

class Inventory {
  public:
    // Throws std::invalid_argument if price x size is not a whole number of
    // Money units, which a fill on the 1c tick always is.
    void apply_fill(const std::string& market, Side side, Price price, SizeCenti size, Money fee);

    // Settles a market: a YES contract pays 10000, a NO pays nothing.
    void settle(const std::string& market, bool yes);

    const Position& position(const std::string& market) const;
    const std::map<std::string, Position>& positions() const { return positions_; }

    // Net YES across the ladder, in hundredths. Every rung pays when V is
    // high, so this is the ladder's directional exposure to the settlement
    // value.
    SizeCenti ladder_net_centi() const;

    Money fees() const;

    // P&L after fees, with each open position valued by `mark` (bps per
    // contract, given the position in hundredths; nullopt means value it at
    // 0 for longs and 10000 for shorts, the worst case). Values round down.
    Money pnl(const std::function<std::optional<Price>(const std::string&, SizeCenti)>& mark) const;

  private:
    std::map<std::string, Position> positions_;
};

}  // namespace mm
