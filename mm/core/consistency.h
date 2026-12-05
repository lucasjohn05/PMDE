#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "core/fees.h"
#include "core/ladder.h"
#include "core/types.h"

namespace mm {

// A place where the ladder's books contradict themselves.
//
// The rungs pay on V > K, so P(Yes) can only fall as K rises, and any
// sequence of probabilities that never rises is a valid distribution. The
// only static arbitrage in such a ladder is a breach of that order: a bid
// on a harder rung (higher strike) above the ask on an easier one. Buying
// YES on the easy rung at its ask and selling YES on the hard rung at its
// bid then costs ask - bid < 0 and pays at least 0 in every outcome: 1 - 1
// if V > K_hard, 0 - 0 if V <= K_easy, and 1 - 0 in between.
struct Violation {
    std::size_t easy = 0;  // rung index of the lower strike
    std::size_t hard = 0;  // rung index of the higher strike
    std::string easy_market;
    std::string hard_market;
    StrikeE4 easy_strike = 0;
    StrikeE4 hard_strike = 0;

    Price easy_ask = 0;  // best YES ask on the easy rung
    Price hard_bid = 0;  // best YES bid on the hard rung
    Price edge = 0;      // hard_bid - easy_ask, per contract, > 0

    // Size at the two best prices: the smaller of the two, in hundredths.
    SizeCenti top_size = 0;

    // Walking both books past the best prices while the bid still exceeds
    // the ask: the total size that could be crossed and its gross profit
    // (sum of size x edge, Money, computed on whole contracts).
    SizeCenti crossable_size = 0;
    Money crossable_gross = 0;

    // The same walk, taking both legs as taker orders and paying Kalshi's
    // fee on each level's fill: gross minus fees. Can be negative.
    Money crossable_net = 0;
};

// Every pair of rungs (any distance apart, not just neighbours) whose
// trusted books breach the order, easiest rung first, then by hard rung.
// Untrusted books are skipped: a stale book is never read.
std::vector<Violation> find_violations(const Ladder& ladder, const FeeSchedule& fees);

}  // namespace mm
