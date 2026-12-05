#include "core/strike.h"

#include <gtest/gtest.h>

namespace mm {
namespace {

TEST(Strike, ParsesExactly) {
    EXPECT_EQ(parse_strike_e4("3.485"), 34850);
    EXPECT_EQ(parse_strike_e4("3.4850"), 34850);
    EXPECT_EQ(parse_strike_e4("3"), 30000);
    EXPECT_EQ(parse_strike_e4("3."), 30000);
    EXPECT_EQ(parse_strike_e4("0.0001"), 1);
    for (const char* bad : {"", ".", "-3.48", "3.48501", "3,48", "3.4.8", "abc", " 3.48"}) {
        EXPECT_EQ(parse_strike_e4(bad), std::nullopt) << bad;
    }
}

TEST(Strike, PricesAndCounts) {
    EXPECT_EQ(parse_price_dollars("0.4100"), 4100);
    EXPECT_EQ(parse_price_dollars("0.41"), 4100);
    EXPECT_EQ(parse_price_dollars("1"), 10000);
    EXPECT_EQ(parse_price_dollars("1.0001"), std::nullopt);
    EXPECT_EQ(parse_price_dollars("-0.01"), std::nullopt);
    EXPECT_EQ(parse_count_centi("1013.00"), 101300);
    EXPECT_EQ(parse_count_centi("0.5"), 50);
    EXPECT_EQ(parse_count_centi("-5.00"), -500);
    EXPECT_EQ(parse_count_centi("1.001"), std::nullopt);
}

}  // namespace
}  // namespace mm
