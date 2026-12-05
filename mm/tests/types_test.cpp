#include "core/types.h"

#include <gtest/gtest.h>

namespace mm {
namespace {

TEST(Types, PriceBoundsAndComplement) {
    EXPECT_TRUE(valid_price(0));
    EXPECT_TRUE(valid_price(10000));
    EXPECT_FALSE(valid_price(-1));
    EXPECT_FALSE(valid_price(10001));
    EXPECT_EQ(complement(4100), 5900);
    static_assert(complement(complement(1234)) == 1234);
}

}  // namespace
}  // namespace mm
