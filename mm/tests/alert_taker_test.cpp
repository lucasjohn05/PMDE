#include "core/alert_taker.h"

#include <gtest/gtest.h>

namespace mm {
namespace {

constexpr TimeMs kRecv = 1'000'000;
constexpr TimeMs kT0 = kRecv + 2000;  // the market is open: T = receive + 2 s
const char* kMarket = "KXAAAGASCDIN-26DEC12-LI";
const char* kToday = "2026-12-11";

AlertSpec spec(const std::string& key = "IN-2026-12-11", const std::string& market = kMarket) {
    return {key, market, kToday, kRecv, kRecv - 3'600'000, kRecv + 86'400'000};
}

RiskLimits limits() {
    RiskLimits l;
    l.max_order_size = 10;
    l.max_position_per_strike = 10;
    l.max_net_exposure = 60;
    l.daily_loss_cap = 25 * 10000;
    return l;
}

// YES bid 40c x 5; YES asks at 75c x 4 and 79c x 20 (NO bids at 25c and
// 21c), and 85c x 50 above the limit.
BookSnapshot book(const std::string& market = kMarket) {
    return {market, 0, {{4000, 500}}, {{2500, 400}, {2100, 2000}, {1500, 5000}}};
}

TEST(AlertTaker, OneTakeAtTheLimitFromT) {
    AlertTaker t(AlertRule{}, limits(), "al");
    ASSERT_TRUE(t.add(spec()));
    EXPECT_FALSE(t.add(spec()));  // the first alert for a state and day only
    t.on_market(book());
    EXPECT_TRUE(t.poll(kT0 - 1, kToday, true).orders.empty());
    const AlertStep s = t.poll(kT0, kToday, true);
    ASSERT_EQ(s.orders.size(), 1u);
    const PlaceOrder& o = s.orders[0];
    EXPECT_EQ(o.market, kMarket);
    EXPECT_EQ(o.side, Side::kBuy);
    EXPECT_EQ(o.price, 8000);
    EXPECT_EQ(o.size, 10);
    EXPECT_TRUE(o.take);
    // In flight: nothing more until it comes back.
    EXPECT_TRUE(t.poll(kT0 + 1, kToday, true).orders.empty());
}

TEST(AlertTaker, ResponseAndFillsAreNotCountedTwice) {
    AlertTaker t(AlertRule{}, limits(), "al");
    t.add(spec());
    t.on_market(book());
    const std::string id = t.poll(kT0, kToday, true).orders.at(0).client_id;
    // The response says 4 filled, then the fill arrives: 4, not 8.
    t.on_done(id, 400);
    EXPECT_EQ(t.on_fill(id, 7500, 400, 300), "IN-2026-12-11");
    EXPECT_EQ(t.holdings().at("IN-2026-12-11").filled_centi, 400);
    // Same book: not tried again. The book changes: the other 6.
    EXPECT_TRUE(t.poll(kT0 + 10, kToday, true).orders.empty());
    t.on_market(BookDelta{kMarket, 0, BookSide::kNo, 2500, -400});
    const AlertStep s = t.poll(kT0 + 20, kToday, true);
    ASSERT_EQ(s.orders.size(), 1u);
    EXPECT_EQ(s.orders[0].size, 6);
    // Fills first, response second: still 6.
    const std::string id2 = s.orders[0].client_id;
    t.on_fill(id2, 7900, 600, 400);
    t.on_done(id2, 600);
    const AlertHolding h = t.holdings().at("IN-2026-12-11");
    EXPECT_EQ(h.filled_centi, 1000);
    EXPECT_EQ(h.cost, 7500 * 4 + 7900 * 6);
    EXPECT_EQ(h.fees, 700);
    const AlertStep done = t.poll(kT0 + 30, kToday, true);
    EXPECT_TRUE(done.orders.empty());
    ASSERT_EQ(done.notes.size(), 1u);
    EXPECT_EQ(done.notes[0].kind, "done");
    EXPECT_FALSE(t.on_fill("not-ours", 7000, 100, 0));
}

TEST(AlertTaker, NothingAboveTheLimitOnAStaleBookOrWithTheFeedDown) {
    AlertTaker t(AlertRule{}, limits(), "al");
    t.add(spec());
    t.on_market(BookSnapshot{kMarket, 0, {{4000, 500}}, {{1500, 5000}}});  // ask 85c
    EXPECT_TRUE(t.poll(kT0, kToday, true).orders.empty());
    t.on_market(book());
    EXPECT_TRUE(t.poll(kT0, kToday, false).orders.empty());  // fill feed down
    t.on_market(BookStale{kMarket, 0, "gap"});
    EXPECT_TRUE(t.poll(kT0, kToday, true).orders.empty());
    t.on_market(book());
    EXPECT_EQ(t.poll(kT0, kToday, true).orders.size(), 1u);
}

TEST(AlertTaker, WindowEnds) {
    AlertTaker t(AlertRule{}, limits(), "al");
    t.add(spec());
    t.on_market(BookSnapshot{kMarket, 0, {{4000, 500}}, {{1500, 5000}}});
    EXPECT_EQ(t.markets_wanted(kT0 - 60'000), std::vector<std::string>{kMarket});
    EXPECT_TRUE(t.markets_wanted(kT0 - 60'001).empty());
    const AlertStep s = t.poll(kT0 + 3'600'000, kToday, true);
    ASSERT_EQ(s.notes.size(), 1u);
    EXPECT_EQ(s.notes[0].kind, "done");
    EXPECT_TRUE(t.markets_wanted(kT0 + 10).empty());
    t.on_market(book());
    EXPECT_TRUE(t.poll(kT0 + 10, kToday, true).orders.empty());  // done stays done
}

TEST(AlertTaker, RiskChecksEveryOrderAndLogsARejectOnce) {
    RiskLimits l = limits();
    l.max_net_exposure = 10;  // one alert's worth across all alerts
    AlertTaker t(AlertRule{}, l, "al");
    t.add(spec(), AlertHolding{1000, 80000, 140, false});  // IN already holds its 10
    t.add(spec("OH-2026-12-11", "KXAAAGASCDOH-26DEC12-LI"));
    t.on_market(book());
    t.on_market(book("KXAAAGASCDOH-26DEC12-LI"));
    AlertStep s = t.poll(kT0, kToday, true);
    EXPECT_TRUE(s.orders.empty());
    ASSERT_EQ(s.notes.size(), 2u);  // IN is done (holds its 10); OH rejected
    EXPECT_EQ(s.notes[1].kind, "risk_reject");
    EXPECT_EQ(s.notes[1].alert, "OH-2026-12-11");
    t.on_market(BookDelta{"KXAAAGASCDOH-26DEC12-LI", 0, BookSide::kYes, 4000, 100});
    s = t.poll(kT0 + 1, kToday, true);
    EXPECT_TRUE(s.notes.empty());  // the same reject is not logged again
}

TEST(AlertTaker, DailyLossCapStopsTheDay) {
    RiskLimits l = limits();
    l.daily_loss_cap = 3 * 10000;
    AlertTaker t(AlertRule{}, l, "al");
    // Held: 10 bought at 80c, fees 14c; the bid is 40c: -$4.14 marked.
    t.add(spec(), AlertHolding{1000, 80000, 1400, true});
    t.add(spec("OH-2026-12-11", "KXAAAGASCDOH-26DEC12-LI"));
    t.on_market(book());
    t.on_market(book("KXAAAGASCDOH-26DEC12-LI"));
    EXPECT_EQ(t.pnl(kToday), 40000 - 80000 - 1400);
    const AlertStep s = t.poll(kT0, kToday, true);
    EXPECT_TRUE(s.orders.empty());
    EXPECT_TRUE(t.killed(kToday));
    EXPECT_EQ(s.notes.at(0).kind, "killed");
    EXPECT_FALSE(t.killed("2026-12-12"));
    EXPECT_EQ(t.pnl("2026-12-12"), 0);
}

TEST(AlertTaker, SimulatedTakeWalksTheAsksToTheLimit) {
    OrderBook b;
    b.apply(book());
    PlaceOrder o{"id", kMarket, Side::kBuy, 8000, 10};
    o.take = true;
    const auto fills = simulate_take(b, o, quadratic_fees(1'000'000));
    ASSERT_EQ(fills.size(), 2u);
    EXPECT_EQ(fills[0].price, 7500);
    EXPECT_EQ(fills[0].size, 400);
    EXPECT_EQ(fills[0].fee, taker_fee(quadratic_fees(1'000'000), 400, 7500));
    EXPECT_EQ(fills[1].price, 7900);
    EXPECT_EQ(fills[1].size, 600);
    o.size = 50;  // more than is at or under 80c: what is there, no more
    EXPECT_EQ(simulate_take(b, o, quadratic_fees(1'000'000)).back().size, 2000);
}

}  // namespace
}  // namespace mm
