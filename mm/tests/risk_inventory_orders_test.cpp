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
    v.position_centi = 1500;
    v.open_same_side_centi = 500;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), std::nullopt);  // 25
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 6), v, lim), RiskReject::kStrikePosition);
    // Selling reduces a long: the same open buys do not count against it.
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 10), v, lim), std::nullopt);
    v = ok_view();
    v.position_centi = -2000;
    v.open_same_side_centi = 300;
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 2), v, lim), std::nullopt);  // -25
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 3), v, lim), RiskReject::kStrikePosition);
    RiskView net = ok_view();
    net.ladder_net_centi = 4500;
    net.open_side_total_centi = 200;
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 4), net, lim), RiskReject::kNetExposure);
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 3), net, lim), std::nullopt);
}

TEST(Risk, GrossLimitCountsPositionsAndEveryOpenOrder) {
    RiskLimits lim;
    RiskView v = ok_view();
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), std::nullopt) << "no gross limit";
    lim.max_gross_contracts = 20;
    v.gross_centi = 1500;  // e.g. 5 held long, 5 short elsewhere, 5 in open orders
    EXPECT_EQ(check_order(order(Side::kBuy, 4000, 5), v, lim), std::nullopt) << "exactly 20";
    v.gross_centi = 1501;
    EXPECT_EQ(check_order(order(Side::kSell, 4000, 5), v, lim), RiskReject::kGrossExposure)
        << "a sell adds to gross too";
    EXPECT_STREQ(to_string(RiskReject::kGrossExposure), "gross_exposure");
}

TEST(Risk, WorstCaseCollateral) {
    RiskLimits lim;  // 25 per strike, 50 net, 1c to 99c
    // 17 strikes: 17 x 25 held + 2 x 50 in open orders, at 99c.
    EXPECT_EQ(worst_case_collateral(lim, 17), Money{525} * 9900);
    // The small profile: 17 x 5 + 2 x 10 = 105 contracts, $103.95, unless
    // the gross limit caps it at 20: $19.80.
    lim.max_position_per_strike = 5;
    lim.max_net_exposure = 10;
    EXPECT_EQ(worst_case_collateral(lim, 17), Money{105} * 9900);
    lim.max_gross_contracts = 20;
    EXPECT_EQ(worst_case_collateral(lim, 17), 198'000);
    EXPECT_EQ(worst_case_collateral(lim, 1), Money{20} * 9900) << "1 x 5 + 2 x 10 = 25 > 20";
    // A wider price band costs more per contract: a 98c bid or 2c offer
    // costs at most 98c; a 1c offer (NO at 99c) costs 99c.
    lim.min_price = 200;
    lim.max_price = 9800;
    EXPECT_EQ(worst_case_collateral(lim, 17), Money{20} * 9800);
}

TEST(Inventory, CashPositionsAndSettlement) {
    Inventory inv;
    inv.apply_fill("A", Side::kBuy, 4000, 1000, 100);  // pay $4.00 for 10, fee 1c
    inv.apply_fill("A", Side::kSell, 4500, 400, 100);  // receive $1.80 for 4, fee 1c
    inv.apply_fill("B", Side::kSell, 2000, 500, 100);  // short 5 YES at 20c
    EXPECT_EQ(inv.position("A").yes_centi, 600);
    EXPECT_EQ(inv.position("B").yes_centi, -500);
    EXPECT_EQ(inv.ladder_net_centi(), 100);
    EXPECT_EQ(inv.fees(), 300);
    // Marked at 50c (A) and 10c (B): cash -4.00 + 1.80 + 1.00, plus
    // 6 x 0.50 - 5 x 0.10, less 3c of fees.
    auto mark = [](const std::string& m, SizeCenti) -> std::optional<Price> {
        return m == "A" ? 5000 : 1000;
    };
    EXPECT_EQ(inv.pnl(mark), (-40000 + 18000 + 10000) + (30000 - 5000) - 300);
    // No mark: the worst case, longs at 0 and shorts at 10000.
    EXPECT_EQ(inv.pnl([](const std::string&, SizeCenti) { return std::nullopt; }),
              (-40000 + 18000 + 10000) - 50000 - 300);
    inv.settle("A", true);   // 6 pay $1
    inv.settle("B", false);  // short YES on a No: keep the premium
    EXPECT_EQ(inv.position("A").yes_centi, 0);
    EXPECT_EQ(inv.pnl(mark), (-40000 + 18000 + 10000) + 60000 - 300);
}

TEST(Inventory, FractionalFills) {
    Inventory inv;
    // Kalshi fills hundredths: 0.37 contracts at 41c costs $0.1517.
    inv.apply_fill("A", Side::kBuy, 4100, 37, 100);
    EXPECT_EQ(inv.position("A").yes_centi, 37);
    EXPECT_EQ(inv.position("A").cash, -1517);
    // Marked at 40c: 0.37 x 0.40 = $0.148, less the fee.
    EXPECT_EQ(inv.pnl([](const std::string&, SizeCenti) { return Price{4000}; }),
              -1517 + 1480 - 100);
    // Off the 1c tick, 0.37 contracts is not a whole number of 1e-4 dollars.
    EXPECT_THROW(inv.apply_fill("A", Side::kBuy, 4150, 37, 0), std::invalid_argument);
    // Marks round down: 0.37 x 40.5c = $0.14985 is valued at $0.1498.
    EXPECT_EQ(inv.pnl([](const std::string&, SizeCenti) { return Price{4050}; }),
              -1517 + 1498 - 100);
}

TEST(OrderManager, Lifecycle) {
    OrderManager om("t");
    const PlaceOrder a = om.place("M", Side::kBuy, 4000, 5);
    EXPECT_EQ(a.client_id, "t-1");
    EXPECT_EQ(om.active("M", Side::kBuy)->state, WorkingOrder::State::kPendingNew);
    EXPECT_TRUE(om.on_exec(exec_report(ExecKind::kAck, "t-1", "M", 1)));
    EXPECT_EQ(om.active("M", Side::kBuy)->state, WorkingOrder::State::kLive);
    ExecReport fill = exec_report(ExecKind::kFill, "t-1", "M", 2);
    fill.size_centi = 200;
    om.on_exec(fill);
    EXPECT_EQ(om.open_centi("M", Side::kBuy), 300);
    auto c = om.cancel("t-1");
    ASSERT_TRUE(c);
    EXPECT_FALSE(om.cancel("t-1")) << "already being cancelled";
    EXPECT_EQ(om.active("M", Side::kBuy), nullptr);
    EXPECT_TRUE(om.cancelling("M", Side::kBuy));
    EXPECT_EQ(om.open_centi(Side::kBuy), 300) << "counted until the cancel is acked";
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
