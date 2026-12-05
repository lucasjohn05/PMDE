#include <gtest/gtest.h>

#include "core/inventory.h"
#include "core/orders.h"
#include "core/risk.h"

namespace mm {
namespace {

RiskView ok_view() {
    RiskView v;
    v.book_trusted = true;
    return v;
}

PlaceOrder order(Side side, Price price, Contracts size) { return {"id", "M", side, price, size}; }

TEST(Risk, AcceptsAnOrdinaryOrder) {
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), ok_view(), RiskLimits{}), std::nullopt);
}

TEST(Risk, EveryReason) {
    const RiskLimits lim;
    RiskView v = ok_view();
    v.killed = true;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), RiskReject::kKilled);
    v = ok_view();
    v.book_trusted = false;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), RiskReject::kStaleBook);
    v = ok_view();
    EXPECT_EQ(check_order(order(Side::kBuy, 0, 5), v, lim), RiskReject::kPrice);
    EXPECT_EQ(check_order(order(Side::kBuy, 9950, 5), v, lim), RiskReject::kPrice);
    EXPECT_EQ(check_order(order(Side::kBuy, 4050, 5), v, lim), RiskReject::kPrice) << "off tick";
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 0), v, lim), RiskReject::kSize);
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 11), v, lim), RiskReject::kSize);
    v.pnl = -lim.daily_loss_cap;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), RiskReject::kDailyLoss);
}

TEST(Risk, WorstCaseCountsOpenOrders) {
    const RiskLimits lim;  // 25 per strike, 50 net
    RiskView v = ok_view();
    v.position = 15;
    v.open_same_side = 5;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), std::nullopt);  // 25
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 6), v, lim), RiskReject::kStrikePosition);
    // Selling reduces a long: the same open buys do not count against it.
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 10), v, lim), std::nullopt);
    v = ok_view();
    v.position = -20;
    v.open_same_side = 3;
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 2), v, lim), std::nullopt);  // -25
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 3), v, lim), RiskReject::kStrikePosition);
    RiskView net = ok_view();
    net.ladder_net = 45;
    net.open_side_total = 2;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 4), net, lim), RiskReject::kNetExposure);
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 3), net, lim), std::nullopt);
}

TEST(Inventory, CashPositionsAndSettlement) {
    Inventory inv;
    inv.apply_fill("A", Side::kBuy, 4000, 10, 100);  // pay $4.00, fee 1c
    inv.apply_fill("A", Side::kSell, 4500, 4, 100);  // receive $1.80, fee 1c
    inv.apply_fill("B", Side::kSell, 2000, 5, 100);  // short 5 YES at 20c
    EXPECT_EQ(inv.position("A").yes, 6);
    EXPECT_EQ(inv.position("B").yes, -5);
    EXPECT_EQ(inv.ladder_net(), 1);
    EXPECT_EQ(inv.fees(), 300);
    // Marked at 50c (A) and 10c (B): cash -4.00 + 1.80 + 1.00, plus
    // 6 x 0.50 - 5 x 0.10, less 3c of fees.
    auto mark = [](const std::string& m, Contracts) -> std::optional<Price> {
        return m == "A" ? 5000 : 1000;
    };
    EXPECT_EQ(inv.pnl(mark), (-40000 + 18000 + 10000) + (30000 - 5000) - 300);
    // No mark: the worst case, longs at 0 and shorts at 10000.
    EXPECT_EQ(inv.pnl([](const std::string&, Contracts) { return std::nullopt; }),
              (-40000 + 18000 + 10000) - 50000 - 300);
    inv.settle("A", true);   // 6 pay $1
    inv.settle("B", false);  // short YES on a No: keep the premium
    EXPECT_EQ(inv.position("A").yes, 0);
    EXPECT_EQ(inv.pnl(mark), (-40000 + 18000 + 10000) + 60000 - 300);
}

TEST(OrderManager, Lifecycle) {
    OrderManager om("t");
    const PlaceOrder a = om.place("M", Side::kBuy, 4000, 5);
    EXPECT_EQ(a.client_id, "t-1");
    EXPECT_EQ(om.active("M", Side::kBuy)->state, WorkingOrder::State::kPendingNew);
    EXPECT_TRUE(om.on_exec(exec_report(ExecKind::kAck, "t-1", "M", 1)));
    EXPECT_EQ(om.active("M", Side::kBuy)->state, WorkingOrder::State::kLive);
    ExecReport fill = exec_report(ExecKind::kFill, "t-1", "M", 2);
    fill.size = 2;
    om.on_exec(fill);
    EXPECT_EQ(om.open_size("M", Side::kBuy), 3);
    auto c = om.cancel("t-1");
    ASSERT_TRUE(c);
    EXPECT_FALSE(om.cancel("t-1")) << "already being cancelled";
    EXPECT_EQ(om.active("M", Side::kBuy), nullptr);
    EXPECT_TRUE(om.cancelling("M", Side::kBuy));
    EXPECT_EQ(om.open_size(Side::kBuy), 3) << "counted until the cancel is acked";
    om.on_exec(exec_report(ExecKind::kCancelReject, "t-1", "M", 3));
    EXPECT_EQ(om.active("M", Side::kBuy)->state, WorkingOrder::State::kLive);
    om.cancel("t-1");
    om.on_exec(exec_report(ExecKind::kCancelAck, "t-1", "M", 4));
    EXPECT_TRUE(om.orders().empty());
    EXPECT_FALSE(om.on_exec(exec_report(ExecKind::kFill, "t-1", "M", 5))) << "unknown now";
    const PlaceOrder b = om.place("M", Side::kSell, 6000, 5);
    om.on_exec(exec_report(ExecKind::kReject, b.client_id, "M", 6));
    EXPECT_TRUE(om.orders().empty());
    om.place("M", Side::kSell, 6000, 5);
    om.place("N", Side::kBuy, 1000, 5);
    EXPECT_EQ(om.cancel_all().size(), 2u);
    EXPECT_TRUE(om.cancel_all().empty());
}

}  // namespace
}  // namespace mm
