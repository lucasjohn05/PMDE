#include "core/fill_sim.h"

#include <gtest/gtest.h>

#include "test_util.h"

namespace mm {
namespace {

PlaceOrder bid(const std::string& id, Price p, Contracts n) { return {id, "M", Side::kBuy, p, n}; }
PlaceOrder ask(const std::string& id, Price p, Contracts n) { return {id, "M", Side::kSell, p, n}; }
Trade sell_yes(TimeMs ts, Price p, int contracts) {
    return {"M", ts, p, SizeCenti{contracts} * 100, TakerSide::kSellYes};
}
Trade buy_yes(TimeMs ts, Price p, int contracts) {
    return {"M", ts, p, SizeCenti{contracts} * 100, TakerSide::kBuyYes};
}

std::vector<ExecReport> fills(const std::vector<ExecReport>& rs) {
    std::vector<ExecReport> out;
    for (const auto& r : rs) {
        if (r.kind == ExecKind::kFill) {
            out.push_back(r);
        }
    }
    return out;
}

TEST(FillSim, MakerFillsOnAQuadraticSeriesAreFree) {
    FillSim sim({0, QueueModel::kFrontOfQueue}, test::gas_fees());
    sim.place(bid("b", 4000, 5), 0);
    const auto r = fills(sim.on_trade(sell_yes(10, 3900, 5)));
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].fee, 0);
}

TEST(FillSim, AckAfterLatencyAndNoFillBeforeIt) {
    FillSim sim({250, QueueModel::kFrontOfQueue}, test::with_maker_fees());
    sim.place(bid("b", 4000, 5), 1000);
    EXPECT_TRUE(sim.on_trade(sell_yes(1100, 3900, 10)).empty()) << "not resting yet";
    auto r = sim.on_trade(sell_yes(1300, 3900, 2));
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].kind, ExecKind::kAck);
    EXPECT_EQ(r[0].ts, 1250);
    EXPECT_EQ(r[1].kind, ExecKind::kFill);
    EXPECT_EQ(r[1].price, 4000) << "a maker fills at its own price";
    EXPECT_EQ(r[1].size_centi, 200);
    EXPECT_EQ(r[1].fee, 1 * kCent);  // 0.0175 * 2 * 0.4 * 0.6 = 0.0084 -> 1c
}

TEST(FillSim, QueueModels) {
    for (QueueModel q : {QueueModel::kFrontOfQueue, QueueModel::kThroughOnly}) {
        FillSim sim({0, q}, test::with_maker_fees());
        sim.place(bid("b", 4000, 5), 0);
        sim.place(ask("a", 4500, 5), 0);
        const bool front = q == QueueModel::kFrontOfQueue;
        EXPECT_EQ(fills(sim.on_trade(sell_yes(10, 4000, 3))).size(), front ? 1u : 0u)
            << "a print at our bid";
        EXPECT_EQ(fills(sim.on_trade(buy_yes(20, 4500, 3))).size(), front ? 1u : 0u)
            << "a print at our ask";
        EXPECT_EQ(fills(sim.on_trade(sell_yes(30, 4100, 3))).size(), 0u) << "above our bid";
        EXPECT_EQ(fills(sim.on_trade(buy_yes(40, 4400, 3))).size(), 0u) << "below our ask";
        EXPECT_EQ(fills(sim.on_trade(buy_yes(50, 3000, 3))).size(), 0u)
            << "a taker buying never hits our bid";
        EXPECT_EQ(fills(sim.on_trade(sell_yes(60, 3900, 1))).size(), 1u) << "through our bid";
    }
}

TEST(FillSim, PartialAndFractionalFills) {
    FillSim sim({0, QueueModel::kFrontOfQueue}, test::with_maker_fees());
    sim.place(bid("b", 4000, 5), 0);
    Trade t = sell_yes(10, 4000, 0);
    t.count = 350;  // 3.5 contracts: Kalshi fills fractions
    auto f = fills(sim.on_trade(t));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].size_centi, 350);
    f = fills(sim.on_trade(sell_yes(20, 3500, 100)));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].size_centi, 150) << "only what is left of the 5";
    EXPECT_EQ(sim.resting(), 0u);
}

TEST(FillSim, CancelTakesLatencyToLand) {
    FillSim sim({100, QueueModel::kFrontOfQueue}, test::with_maker_fees());
    sim.place(bid("b", 4000, 5), 0);
    sim.advance(100);
    sim.cancel({"b", "M"}, 500);
    EXPECT_EQ(fills(sim.on_trade(sell_yes(550, 4000, 1))).size(), 1u)
        << "still resting until the cancel lands";
    auto r = sim.on_trade(sell_yes(650, 4000, 1));
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].kind, ExecKind::kCancelAck);
    EXPECT_EQ(r[0].ts, 600);
    EXPECT_EQ(sim.resting(), 0u);
}

TEST(FillSim, OnlyItsOwnMarket) {
    FillSim sim({0, QueueModel::kFrontOfQueue}, test::with_maker_fees());
    sim.place(bid("b", 4000, 5), 0);
    Trade t = sell_yes(10, 3000, 5);
    t.market = "OTHER";
    EXPECT_TRUE(fills(sim.on_trade(t)).empty());
}

}  // namespace
}  // namespace mm
