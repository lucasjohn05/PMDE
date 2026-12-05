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

namespace mm {

// One violation of one rung pair, from when it was first seen to when it
// was gone: how long the ladder contradicted itself, and how badly.
struct ViolationEpisode {
    std::string easy_market;
    std::string hard_market;
    StrikeE4 easy_strike = 0;
    StrikeE4 hard_strike = 0;
    TimeMs start = 0;
    TimeMs end = 0;  // first time it was seen gone (or the last update, if open_at_end)
    bool open_at_end = false;
    int updates = 0;  // evaluations it was seen in
    Price max_edge = 0;
    SizeCenti max_top_size = 0;
    SizeCenti max_crossable_size = 0;
    Money max_crossable_gross = 0;
    Money max_crossable_net = 0;  // the best net-of-fees value seen; may be negative
    Price first_edge = 0;
    SizeCenti first_top_size = 0;
};

// Turns a stream of find_violations results into episodes. Feed it every
// evaluation, in time order; it returns the episodes that ended.
class ViolationTracker {
  public:
    std::vector<ViolationEpisode> update(TimeMs ts, const std::vector<Violation>& now);

    // Ends every open episode at ts, flagged open_at_end.
    std::vector<ViolationEpisode> finish(TimeMs ts);

    std::size_t open() const { return open_.size(); }

  private:
    std::vector<ViolationEpisode> open_;
};

}  // namespace mm
