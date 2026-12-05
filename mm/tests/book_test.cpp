#include "core/book.h"

#include <gtest/gtest.h>

#include "test_util.h"

namespace mm {
namespace {

using test::snapshot;

TEST(OrderBook, UntrustedUntilSnapshot) {
    OrderBook b;
    EXPECT_FALSE(b.trusted());
    EXPECT_FALSE(b.apply(BookDelta{"M", 0, BookSide::kYes, 4000, 500}));
    EXPECT_EQ(b.best_bid(), std::nullopt);
}

TEST(OrderBook, SnapshotGivesYesBidsAndAsks) {
    OrderBook b;
    b.apply(snapshot("M", {{4100, 3}, {4000, 10}}, {{4200, 5}, {4500, 1}}));
    ASSERT_TRUE(b.trusted());
    EXPECT_EQ(b.best_bid(), (Quote{4100, 300}));
    EXPECT_EQ(b.best_ask(), (Quote{4200, 500}));
    auto asks = b.asks();
    ASSERT_EQ(asks.size(), 2u);
    EXPECT_EQ(asks[0], (Quote{4200, 500}));
    EXPECT_EQ(asks[1], (Quote{4500, 100}));
    auto bids = b.bids();
    ASSERT_EQ(bids.size(), 2u);
    EXPECT_EQ(bids[0], (Quote{4100, 300}));
    EXPECT_EQ(b.ask_size_at(4500), 100);
    EXPECT_EQ(b.bid_size_at(4000), 1000);
}

TEST(OrderBook, DeltasAddRemoveAndRejectNegative) {
    OrderBook b;
    b.apply(snapshot("M", {{4100, 3}}, {{4200, 5}}));
    // A NO bid at 5700 is a YES ask at 4300, behind the best (4200).
    EXPECT_TRUE(b.apply(BookDelta{"M", 1, BookSide::kNo, 5700, 200}));
    EXPECT_EQ(b.best_ask(), (Quote{4200, 500}));
    // The best ask leaves entirely.
    EXPECT_TRUE(b.apply(BookDelta{"M", 2, BookSide::kNo, 5800, -500}));
    EXPECT_EQ(b.best_ask(), (Quote{4300, 200}));
    // A better bid arrives.
    EXPECT_TRUE(b.apply(BookDelta{"M", 3, BookSide::kYes, 4150, 50}));
    EXPECT_EQ(b.best_bid(), (Quote{4150, 50}));
    // Removing more than rests is a missing delta: the book goes stale and
    // stays stale through later deltas until a snapshot.
    EXPECT_FALSE(b.apply(BookDelta{"M", 4, BookSide::kYes, 4100, -400}));
    EXPECT_FALSE(b.trusted());
    EXPECT_FALSE(b.apply(BookDelta{"M", 5, BookSide::kYes, 4100, 100}));
    b.apply(snapshot("M", {{3900, 1}}, {}));
    EXPECT_TRUE(b.trusted());
    EXPECT_EQ(b.best_bid(), (Quote{3900, 100}));
    EXPECT_EQ(b.best_ask(), std::nullopt);
}

TEST(OrderBook, OutOfRangePriceMakesStale) {
    OrderBook b;
    b.apply(snapshot("M", {{4100, 3}}, {}));
    EXPECT_FALSE(b.apply(BookDelta{"M", 1, BookSide::kYes, 10001, 100}));
    EXPECT_FALSE(b.trusted());
    BookSnapshot bad = snapshot("M", {{4100, 3}}, {});
    bad.yes.push_back({-1, 100});
    b.apply(bad);
    EXPECT_FALSE(b.trusted()) << "a snapshot with a bad level is not trusted";
}

TEST(OrderBook, StaleMark) {
    OrderBook b;
    b.apply(snapshot("M", {{4100, 3}}, {}));
    b.mark_stale();
    EXPECT_FALSE(b.trusted());
}

}  // namespace
}  // namespace mm
