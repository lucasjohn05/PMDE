#include "io/rfc3339.h"

#include <gtest/gtest.h>

namespace mm::io {
namespace {

TEST(Rfc3339, ParsesKalshiTimes) {
    // 2026-12-05T04:59:00Z, from the close_time of KXAAAGASD-26DEC05.
    EXPECT_EQ(parse_rfc3339_ms("2026-12-05T04:59:00Z"), 1796446740000);
    EXPECT_EQ(parse_rfc3339_ms("2026-12-04T13:00:00Z"), 1796389200000);  // its open_ms
    EXPECT_EQ(parse_rfc3339_ms("2026-12-04T00:45:59.746728Z"), 1796345159746);
    EXPECT_EQ(parse_rfc3339_ms("1970-01-01T00:00:00.5Z"), 500);
    for (const char* bad :
         {"", "2026-12-05", "2026-12-05T04:59:00", "2026-12-05T04:59:00+01:00",
          "2026-13-05T04:59:00Z", "2026-12-05T04:59:00.Z", "2026-12-05 04:59:00Z"}) {
        EXPECT_EQ(parse_rfc3339_ms(bad), std::nullopt) << bad;
    }
}

TEST(Rfc3339, FormatRoundTrips) {
    EXPECT_EQ(format_rfc3339_ms(1796446740000), "2026-12-05T04:59:00.000Z");
    for (TimeMs t : {TimeMs{0}, TimeMs{951782400123}, TimeMs{1796345159746}}) {
        EXPECT_EQ(parse_rfc3339_ms(format_rfc3339_ms(t)), t);
    }
}

}  // namespace
}  // namespace mm::io
