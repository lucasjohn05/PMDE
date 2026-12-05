#include "core/consistency.h"

#include <gtest/gtest.h>

#include "test_util.h"

namespace mm {
namespace {

using test::snapshot;

// Three rungs: 3.480 (easy), 3.485, 3.490 (hard).
Ladder ladder() {
    Ladder l;
    l.add_rung("A", 34800);
    l.add_rung("B", 34850);
    l.add_rung("C", 34900);
    return l;
}

TEST(Consistency, OrderedLadderHasNoViolation) {
    Ladder l = ladder();
    l.apply(snapshot("A", {{6000, 10}}, {{6200, 10}}));
    l.apply(snapshot("B", {{4000, 10}}, {{4200, 10}}));
    l.apply(snapshot("C", {{2000, 10}}, {{2200, 10}}));
    EXPECT_TRUE(find_violations(l, FeeSchedule{}).empty());
}

TEST(Consistency, LockedIsNotAViolation) {
    Ladder l = ladder();
    l.apply(snapshot("A", {{4000, 10}}, {{4200, 10}}));
    l.apply(snapshot("B", {{4200, 10}}, {{4400, 10}}));  // B's bid equals A's ask
    EXPECT_TRUE(find_violations(l, FeeSchedule{}).empty());
}

TEST(Consistency, HarderBidAboveEasierAskWithDepth) {
    Ladder l = ladder();
    // A's asks: 40c x 5, 41c x 10, 45c x 100.
    l.apply(snapshot("A", {{3800, 10}}, {{4000, 5}, {4100, 10}, {4500, 100}}));
    // B's bids: 43c x 8, 42c x 20, 39c x 50.
    l.apply(snapshot("B", {{4300, 8}, {4200, 20}, {3900, 50}}, {{4600, 10}}));
    auto v = find_violations(l, FeeSchedule{});
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].easy_market, "A");
    EXPECT_EQ(v[0].hard_market, "B");
    EXPECT_EQ(v[0].easy_ask, 4000);
    EXPECT_EQ(v[0].hard_bid, 4300);
    EXPECT_EQ(v[0].edge, 300);
    EXPECT_EQ(v[0].top_size, 500);  // min(8, 5) contracts, in hundredths
    // Walk: 5 @ (43 - 40), 3 @ (43 - 41), 7 @ (42 - 41); then 42 vs 45 stops.
    EXPECT_EQ(v[0].crossable_size, 1500);
    EXPECT_EQ(v[0].crossable_gross, 5 * 300 + 3 * 200 + 7 * 100);
    // Taker fees on both legs of each level (cents, rounded up per fill):
    // 5@40: 0.084->9  5@43: 0.0858->9   3@41: 0.0508->6  3@43: 0.0515->6
    // 7@41: 0.1185->12 7@42: 0.1194->12
    const Money fees = (9 + 9 + 6 + 6 + 12 + 12) * kCent;
    EXPECT_EQ(v[0].crossable_net, v[0].crossable_gross - fees);
    EXPECT_LT(v[0].crossable_net, 0) << "a 1-3c cross at these sizes does not pay the fees";
}

TEST(Consistency, NonAdjacentAndStaleRungs) {
    Ladder l = ladder();
    l.apply(snapshot("A", {{3000, 10}}, {{3500, 10}}));
    l.apply(snapshot("C", {{3600, 4}}, {{3900, 10}}));  // C (hardest) bids above A's ask
    auto v = find_violations(l, FeeSchedule{});         // B has no book yet
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].easy, 0u);
    EXPECT_EQ(v[0].hard, 2u);
    EXPECT_EQ(v[0].edge, 100);
    l.apply(BookStale{"C", 0, "dropped"});
    EXPECT_TRUE(find_violations(l, FeeSchedule{}).empty()) << "a stale book is never read";
}

TEST(Consistency, ReportsEveryBreachedPair) {
    Ladder l = ladder();
    l.apply(snapshot("A", {{4000, 10}}, {{4500, 10}}));
    l.apply(snapshot("B", {{4600, 10}}, {{4700, 10}}));
    l.apply(snapshot("C", {{4800, 10}}, {{4900, 10}}));
    auto v = find_violations(l, FeeSchedule{});
    ASSERT_EQ(v.size(), 3u);  // A-B, A-C, B-C
    EXPECT_EQ(v[0].hard_market, "B");
    EXPECT_EQ(v[1].hard_market, "C");
    EXPECT_EQ(v[2].easy_market, "B");
}

}  // namespace
}  // namespace mm
