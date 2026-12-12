#include "app/alert_feed.h"

#include <gtest/gtest.h>

#include "io/kalshi_rest.h"

namespace mm::app {
namespace {

using nlohmann::json;

TEST(AlertFeed, ParsesLiveStateAlertsOnly) {
    const json post = {
        {"recv_ms", 1797000000000},
        {"day_x", "2026-12-11"},
        {"backlog", false},
        {"alerts", {{{"state", "IN"}, {"price", 2.99}}, {{"state", "OH"}, {"price", 3.09}}}},
        {"shadow", {{{"state", "IL"}, {"place", "Chicagoland"}}}}};
    const auto got = parse_post(post);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].key, "IN-2026-12-11");
    EXPECT_EQ(got[0].recv_ms, 1797000000000);
    EXPECT_EQ(got[1].state, "OH");
    json backlog = post;
    backlog["backlog"] = true;
    EXPECT_TRUE(parse_post(backlog).empty());
    json reply = post;
    reply["reply"] = true;
    EXPECT_TRUE(parse_post(reply).empty());
    EXPECT_TRUE(parse_post(json{{"recv_ms", 1}, {"day_x", "2026-12-11"}, {"alerts", json::array()}})
                    .empty());
    EXPECT_TRUE(parse_post(json::array()).empty());
}

TEST(AlertFeed, LiMarketIsDayXPlusOne) {
    EXPECT_EQ(li_market("IN", "2026-12-11"), "KXAAAGASCDIN-26DEC12-LI");
    EXPECT_EQ(li_market("WI", "2026-12-31"), "KXAAAGASCDWI-27JAN01-LI");
    EXPECT_EQ(li_market("OH", "2028-02-28"), "KXAAAGASCDOH-28FEB29-LI");
    EXPECT_THROW(li_market("OH", "12/11/2026"), std::invalid_argument);
    EXPECT_EQ(event_of_market("KXAAAGASCDIN-26DEC12-LI"), "KXAAAGASCDIN-26DEC12");
}

TEST(AlertFeed, NewYorkDate) {
    // 2026-12-11 03:30Z is 22:30 EST on 12-10; 05:00Z is midnight.
    EXPECT_EQ(ny_date(1796959800000), "2026-12-10");
    EXPECT_EQ(ny_date(1796965200000), "2026-12-11");
    EXPECT_EQ(ny_date(1796965199999), "2026-12-10");
    // Daylight time: 2026-07-01 03:59:59Z is 23:59:59 EDT on 06-30.
    EXPECT_EQ(ny_date(1782878399000), "2026-06-30");
    EXPECT_EQ(ny_date(1782878400000), "2026-07-01");
    // The switch: 2026-03-08 06:59Z is 01:59 EST; 07:00Z is 03:00 EDT, same day.
    EXPECT_EQ(ny_date(1772953140000), "2026-03-08");
    // 2026-11-01 04:30Z: 00:30 EDT on 11-01 (EDT until 06:00Z).
    EXPECT_EQ(ny_date(1793507400000), "2026-11-01");
}

TEST(AlertFeed, StateRoundTrips) {
    AlertState s;
    s.killed_day = "2026-12-11";
    s.alerts["IN-2026-12-11"] = {
        AlertSpec{"IN-2026-12-11", "KXAAAGASCDIN-26DEC12-LI", "2026-12-11", 5, 6, 7},
        AlertHolding{1000, 79000, 1400, true}};
    const AlertState r = alert_state_from_json(json::parse(to_json(s).dump()));
    EXPECT_EQ(r.killed_day, "2026-12-11");
    const auto& [a, h] = r.alerts.at("IN-2026-12-11");
    EXPECT_EQ(a.market, "KXAAAGASCDIN-26DEC12-LI");
    EXPECT_EQ(a.close_ms, 7);
    EXPECT_EQ(h.filled_centi, 1000);
    EXPECT_EQ(h.cost, 79000);
    EXPECT_TRUE(h.done);
}

TEST(AlertFeed, TakerOrderBodyIsImmediateOrCancel) {
    PlaceOrder o{"al1-1", "KXAAAGASCDIN-26DEC12-LI", Side::kBuy, 8000, 10};
    o.take = true;
    const json j = io::KalshiRest::order_body(o);
    EXPECT_EQ(j.at("time_in_force"), "immediate_or_cancel");
    EXPECT_FALSE(j.contains("post_only"));
    EXPECT_EQ(j.at("price"), "0.8000");
    EXPECT_EQ(j.at("self_trade_prevention_type"), "taker_at_cross");
    o.take = false;
    EXPECT_EQ(io::KalshiRest::order_body(o).at("post_only"), true);
}

}  // namespace
}  // namespace mm::app
