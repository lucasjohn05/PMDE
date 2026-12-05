#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "core/book.h"
#include "core/events.h"
#include "core/types.h"

namespace mm {

// One rung of the ladder: a market paying on V > strike, and its book.
struct Rung {
    std::string market;
    StrikeE4 strike = 0;
    OrderBook book;
};

// One event's rungs, kept in ascending strike order: rung 0 is the
// easiest (most likely Yes), the last is the hardest. Rungs Kalshi adds
// during the day are inserted in place (open-questions Q7).
class Ladder {
  public:
    // Adds a rung. A market already present, or a second rung at the same
    // strike, is ignored and returns false.
    bool add_rung(std::string market, StrikeE4 strike);

    // Routes a book event (snapshot, delta, stale) to its rung's book.
    // Returns false for a market not in the ladder, for a trade, and for a
    // delta the book rejected (which leaves that book stale).
    bool apply(const MarketEvent& e);

    std::optional<std::size_t> index_of(const std::string& market) const;
    const std::vector<Rung>& rungs() const { return rungs_; }
    std::vector<StrikeE4> strikes() const;
    std::size_t size() const { return rungs_.size(); }

  private:
    std::vector<Rung> rungs_;
};

}  // namespace mm
