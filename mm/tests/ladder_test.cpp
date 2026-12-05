#include "core/ladder.h"

#include <gtest/gtest.h>

#include "test_util.h"

namespace mm {
namespace {

TEST(Ladder, KeepsStrikeOrderAndRoutesEvents) {
    Ladder l;
    EXPECT_TRUE(l.add_rung("G-3.49", 34900));
    EXPECT_TRUE(l.add_rung("G-3.48", 34800));
    EXPECT_TRUE(l.add_rung("G-3.485", 34850));  // a rung added later lands in place
    EXPECT_FALSE(l.add_rung("G-3.48", 34800));
    EXPECT_FALSE(l.add_rung("OTHER", 34800));
    EXPECT_EQ(l.strikes(), (std::vector<StrikeE4>{34800, 34850, 34900}));

    EXPECT_TRUE(l.apply(test::snapshot("G-3.485", {{4100, 1}}, {})));
    EXPECT_TRUE(l.rungs()[1].book.trusted());
    EXPECT_FALSE(l.apply(test::snapshot("NOT-A-RUNG", {}, {})));
    EXPECT_FALSE(l.apply(Trade{"G-3.485", 0, 4100, 100, TakerSide::kSellYes}));
    EXPECT_TRUE(l.apply(BookStale{"G-3.485", 0, "dropped"}));
    EXPECT_FALSE(l.rungs()[1].book.trusted());
}

}  // namespace
}  // namespace mm
