#include "core/strategy.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>

#include "test_util.h"

namespace mm {
namespace {

using test::snapshot;

template <typename T>
std::vector<T> logs_of(const Output& o) {
    std::vector<T> out;
    for (const auto& l : o.logs) {
        if (const auto* x = std::get_if<T>(&l)) {
            out.push_back(*x);
        }
    }
    return out;
}

template <typename T>
std::vector<T> actions_of(const Output& o) {
    std::vector<T> out;
    for (const auto& a : o.actions) {
        if (const auto* x = std::get_if<T>(&a)) {
            out.push_back(*x);
        }
    }
    return out;
}

ModelParams params(double mean) { return test::normal_params("G", mean, 0.004); }

// Two rungs around a mean of 3.4825: fair about 70% and 30%.
struct Rig {
    Strategy s;
    explicit Rig(StrategyConfig cfg = test::strategy_config()) : s(std::move(cfg)) {
        s.add_rung(0, "G-3.480", 34800);
        s.add_rung(0, "G-3.485", 34850);
        s.on_market(snapshot("G-3.480", {{5000, 10}}, {{9000, 10}}, 1));
        s.on_market(snapshot("G-3.485", {{1000, 10}}, {{5000, 10}}, 1));
    }
};

TEST(Strategy, SkipsARungFarFromTheMarketAndLogsEachSkip) {
    Rig r;
    Output o = r.s.on_params(10, params(3.4825));
    EXPECT_EQ(actions_of<PlaceOrder>(o).size(), 4u);
    // G-3.480's fair is about 70c. The market moves to 10c/20c: a 55c gap.
    o = r.s.on_market(snapshot("G-3.480", {{1000, 10}}, {{2000, 10}}, 20));
    auto skips = logs_of<SkipLog>(o);
    ASSERT_EQ(skips.size(), 1u);
    EXPECT_TRUE(skips[0].skipping);
    EXPECT_EQ(skips[0].market, "G-3.480");
    EXPECT_EQ(skips[0].book.mid, 1500);
    EXPECT_EQ(skips[0].threshold, 1500);
    EXPECT_GT(skips[0].book.gap, 1500);
    EXPECT_EQ(skips[0].ts, 20);
    // Both G-3.480 orders are cancelled. (G-3.485's bid may move too: our
    // quotes never contradict the new G-3.480 book.)
    const auto cancels = actions_of<CancelOrder>(o);
    EXPECT_EQ(std::count_if(cancels.begin(), cancels.end(),
                            [](const CancelOrder& c) { return c.market == "G-3.480"; }),
              2);
    // While skipped: no new G-3.480 orders and no repeated log lines.
    Output acked;
    for (const auto& c : cancels) {
        acked.append(r.s.on_exec(exec_report(ExecKind::kCancelAck, c.client_id, c.market, 30)));
    }
    acked.append(r.s.on_market(BookDelta{"G-3.480", 35, BookSide::kYes, 1100, 100}));
    for (const auto& p : actions_of<PlaceOrder>(acked)) {
        EXPECT_NE(p.market, "G-3.480");
    }
    EXPECT_TRUE(logs_of<SkipLog>(acked).empty());
    // The market comes back to 60c/80c: quoting resumes.
    o = r.s.on_market(snapshot("G-3.480", {{6000, 10}}, {{8000, 10}}, 40));
    skips = logs_of<SkipLog>(o);
    ASSERT_EQ(skips.size(), 1u);
    EXPECT_FALSE(skips[0].skipping);
    const auto places = actions_of<PlaceOrder>(o);
    EXPECT_EQ(std::count_if(places.begin(), places.end(),
                            [](const PlaceOrder& p) { return p.market == "G-3.480"; }),
              2);
}

TEST(Strategy, TheGapThresholdIsConfigurable) {
    StrategyConfig cfg = test::strategy_config();
    cfg.max_fair_market_gap = 6000;
    Strategy s(cfg);
    s.add_rung(0, "G-3.480", 34800);
    s.add_rung(0, "G-3.485", 34850);
    s.on_market(snapshot("G-3.480", {{1000, 10}}, {{2000, 10}}, 1));
    s.on_market(snapshot("G-3.485", {{1000, 10}}, {{5000, 10}}, 1));
    const Output o = s.on_params(10, params(3.4825));
    EXPECT_TRUE(logs_of<SkipLog>(o).empty());
    EXPECT_EQ(actions_of<PlaceOrder>(o).size(), 4u);
}

TEST(Strategy, GrossLimitStopsNewOrdersOnceReached) {
    StrategyConfig cfg = test::strategy_config();
    cfg.risk.max_gross_contracts = 10;  // room for two of the four 5-lots
    Rig r(cfg);
    const Output o = r.s.on_params(10, params(3.4825));
    EXPECT_EQ(actions_of<PlaceOrder>(o).size(), 2u);
    const auto rejects = logs_of<RiskRejectLog>(o);
    ASSERT_FALSE(rejects.empty());
    EXPECT_EQ(rejects[0].reason, RiskReject::kGrossExposure);
}

TEST(Strategy, RefusesToRunWithoutAFeeSchedule) {
    EXPECT_THROW(Strategy{StrategyConfig{}}, std::invalid_argument);
}

TEST(Strategy, NoQuotesWithoutParamsThenQuotesEveryRung) {
    Rig r;
    EXPECT_TRUE(r.s.orders().orders().empty());
    Output o = r.s.on_params(10, params(3.4825));
    EXPECT_EQ(logs_of<FairLog>(o).size(), 1u);
    const auto places = actions_of<PlaceOrder>(o);
    ASSERT_EQ(places.size(), 4u);
    for (const auto& p : places) {
        EXPECT_EQ(p.size, 5);
        EXPECT_EQ(p.price % kTick, 0);
    }
    EXPECT_EQ(r.s.orders().orders().size(), 4u);
}

TEST(Strategy, ReplacesOnlyWhenTheTargetMoves) {
    StrategyConfig cfg = test::strategy_config();
    cfg.max_fair_market_gap = kMaxPrice;  // the move below takes both rungs past 15c
    Rig r(cfg);
    r.s.on_params(10, params(3.4825));
    // A book change that moves no target: nothing to send.
    Output o = r.s.on_market(BookDelta{"G-3.480", 20, BookSide::kYes, 4900, 100});
    EXPECT_TRUE(o.actions.empty());
    // New params move every fair: cancels go out, replacements wait for
    // the cancel acks.
    o = r.s.on_params(30, params(3.4850));
    const auto cancels = actions_of<CancelOrder>(o);
    EXPECT_FALSE(cancels.empty());
    EXPECT_TRUE(actions_of<PlaceOrder>(o).empty()) << "one order per side at a time";
    Output acked;
    for (const auto& c : cancels) {
        acked.append(r.s.on_exec(exec_report(ExecKind::kCancelAck, c.client_id, c.market, 40)));
    }
    EXPECT_EQ(actions_of<PlaceOrder>(acked).size(), cancels.size());
}

TEST(Strategy, FillMovesInventoryAndSkewsQuotes) {
    Rig r;
    Output o = r.s.on_params(10, params(3.4825));
    const auto places = actions_of<PlaceOrder>(o);
    const PlaceOrder* buy = nullptr;
    for (const auto& p : places) {
        if (p.market == "G-3.480" && p.side == Side::kBuy) {
            buy = &p;
        }
    }
    ASSERT_NE(buy, nullptr);
    ExecReport f = exec_report(ExecKind::kFill, buy->client_id, buy->market, 20);
    f.side = Side::kBuy;
    f.price = buy->price;
    f.size_centi = 500;
    f.fee = 100;
    o = r.s.on_exec(f);
    EXPECT_EQ(r.s.inventory().position("G-3.480").yes_centi, 500);
    EXPECT_EQ(logs_of<ExecLog>(o).at(0).position_after_centi, 500);
    // Long 5: reservation falls by 5 x 20 + 5 x 5 = 125 bps, so the ask on
    // that rung moves down and the old one is cancelled.
    EXPECT_FALSE(actions_of<CancelOrder>(o).empty());
}

TEST(Strategy, StaleBookCancelsThatRung) {
    Rig r;
    r.s.on_params(10, params(3.4825));
    Output o = r.s.on_market(BookStale{"G-3.485", 20, "dropped"});
    const auto cancels = actions_of<CancelOrder>(o);
    ASSERT_EQ(cancels.size(), 2u);
    for (const auto& c : cancels) {
        EXPECT_EQ(c.market, "G-3.485");
    }
}

TEST(Strategy, KillCancelsEverythingAndStopsQuoting) {
    Rig r;
    r.s.on_params(10, params(3.4825));
    Output o = r.s.kill(20, "kill switch");
    EXPECT_EQ(actions_of<CancelOrder>(o).size(), 4u);
    EXPECT_EQ(logs_of<KillLog>(o).size(), 1u);
    o = r.s.on_params(30, params(3.4900));
    EXPECT_TRUE(actions_of<PlaceOrder>(o).empty());
    EXPECT_TRUE(r.s.killed());
}

TEST(Strategy, HaltCancelsEverythingAndResumeRequotes) {
    Rig r;
    r.s.on_params(10, params(3.4825));
    Output o = r.s.halt(20, "user feed down");
    EXPECT_EQ(actions_of<CancelOrder>(o).size(), 4u);
    ASSERT_EQ(logs_of<HaltLog>(o).size(), 1u);
    EXPECT_TRUE(logs_of<HaltLog>(o)[0].halted);
    EXPECT_TRUE(r.s.halt(21, "again").logs.empty()) << "halting twice does nothing";
    // Nothing is placed while halted, even after the cancels land.
    Output acks;
    for (const auto& c : actions_of<CancelOrder>(o)) {
        acks.append(r.s.on_exec(exec_report(ExecKind::kCancelAck, c.client_id, c.market, 30)));
    }
    EXPECT_TRUE(actions_of<PlaceOrder>(acks).empty());
    o = r.s.resume(40);
    EXPECT_EQ(actions_of<PlaceOrder>(o).size(), 4u);
    EXPECT_FALSE(r.s.halted());
    EXPECT_FALSE(r.s.killed());
}

TEST(Strategy, StopsQuotingBeforeTheClose) {
    StrategyConfig cfg = test::strategy_config();
    cfg.stop_quoting_at = 1000;
    Strategy s(cfg);
    s.add_rung(0, "G-3.480", 34800);
    s.on_market(snapshot("G-3.480", {{5000, 10}}, {{9000, 10}}, 1));
    EXPECT_EQ(actions_of<PlaceOrder>(s.on_params(10, params(3.4825))).size(), 2u);
    Output o = s.on_market(BookDelta{"G-3.480", 1000, BookSide::kYes, 4900, 100});
    EXPECT_EQ(actions_of<CancelOrder>(o).size(), 2u);
}

TEST(Strategy, RiskRejectsAreLoggedOnceAndNothingIsSent) {
    StrategyConfig cfg = test::strategy_config();
    cfg.risk.max_order_size = 3;  // below the quote size of 5
    Strategy s(cfg);
    s.add_rung(0, "G-3.480", 34800);
    s.on_market(snapshot("G-3.480", {{5000, 10}}, {{9000, 10}}, 1));
    Output o = s.on_params(10, params(3.4825));
    EXPECT_TRUE(o.actions.empty());
    EXPECT_EQ(logs_of<RiskRejectLog>(o).size(), 2u);
    o = s.on_market(BookDelta{"G-3.480", 20, BookSide::kYes, 4900, 100});
    EXPECT_TRUE(logs_of<RiskRejectLog>(o).empty()) << "the same reject is not logged again";
}

TEST(Strategy, DailyLossCapKills) {
    StrategyConfig cfg = test::strategy_config();
    // $2. The fill below buys 5 at 70c with the bid at 50c: $1 down at
    // once, under the cap; the bid then collapses to 1c: $3.45 down.
    cfg.risk.daily_loss_cap = 20000;
    Strategy s(cfg);
    s.add_rung(0, "G-3.480", 34800);
    s.on_market(snapshot("G-3.480", {{5000, 10}}, {{9000, 10}}, 1));
    Output o = s.on_params(10, params(3.4825));
    const auto buy = actions_of<PlaceOrder>(o).at(0);
    ExecReport f = exec_report(ExecKind::kFill, buy.client_id, buy.market, 20);
    f.side = buy.side;
    f.price = buy.price;
    f.size_centi = 500;
    ASSERT_EQ(f.price, 7000);
    s.on_exec(f);
    EXPECT_FALSE(s.killed());
    o = s.on_market(snapshot("G-3.480", {{100, 10}}, {{9000, 10}}, 30));
    EXPECT_TRUE(s.killed());
    ASSERT_EQ(logs_of<KillLog>(o).size(), 1u);
    EXPECT_EQ(logs_of<KillLog>(o)[0].reason, "daily loss cap");
}

TEST(Strategy, LogsLadderViolations) {
    Rig r;
    // The harder rung's bid jumps above the easier rung's ask, then leaves.
    r.s.on_market(BookDelta{"G-3.485", 10, BookSide::kYes, 9500, 100});
    Output o = r.s.on_market(BookDelta{"G-3.485", 30, BookSide::kYes, 9500, -100});
    const auto v = logs_of<ViolationLog>(o);
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].episode.max_edge, 500);
    EXPECT_EQ(v[0].episode.end - v[0].episode.start, 20);
}

StrategyConfig anchored(bool book_has_own_orders = false) {
    StrategyConfig cfg = test::strategy_config();
    cfg.fair_mode = FairMode::kMidAnchored;
    cfg.mid_weight = 0.2;
    cfg.book_has_own_orders = book_has_own_orders;
    return cfg;
}

QuoteLog quote_for(const Output& o, const std::string& market) {
    for (const auto& q : logs_of<QuoteLog>(o)) {
        if (q.market == market) {
            return q;
        }
    }
    ADD_FAILURE() << "no quote record for " << market;
    return {};
}

TEST(Strategy, MidAnchoredQuotesAFifthOfTheWayToTheModel) {
    Rig r(anchored());
    Output o = r.s.on_params(10, params(3.4825));
    const Price model = logs_of<FairLog>(o).at(0).fairs.at(0).fair;
    // G-3.480: book 50c/90c, mid 70c.
    QuoteLog q = quote_for(o, "G-3.480");
    EXPECT_EQ(q.inputs.mode, FairMode::kMidAnchored);
    EXPECT_DOUBLE_EQ(q.inputs.weight, 0.2);
    EXPECT_EQ(q.inputs.model, model);
    EXPECT_EQ(q.inputs.mid, 7000);
    EXPECT_EQ(q.target.fair, anchored_fair(7000, model, 0.2));
    // The market moves to 60c/66c (mid 63c): the fair follows it.
    o = r.s.on_market(snapshot("G-3.480", {{6000, 10}}, {{6600, 10}}, 20));
    q = quote_for(o, "G-3.480");
    EXPECT_EQ(q.inputs.mid, 6300);
    EXPECT_EQ(q.target.fair, 6300 + std::lround(0.2 * (model - 6300)));
}

TEST(Strategy, ModelModeQuotesTheModel) {
    Rig r;  // test::strategy_config(): kModel
    const Output o = r.s.on_params(10, params(3.4825));
    const QuoteLog q = quote_for(o, "G-3.480");
    EXPECT_EQ(q.inputs.mode, FairMode::kModel);
    EXPECT_FALSE(q.inputs.mid);
    EXPECT_EQ(q.target.fair, logs_of<FairLog>(o).at(0).fairs.at(0).fair);
}

TEST(Strategy, MidAnchoredDoesNotQuoteAOneSidedMarket) {
    Rig r(anchored());
    r.s.on_params(10, params(3.4825));
    const Output o = r.s.on_market(snapshot("G-3.480", {{6000, 10}}, {}, 20));
    const QuoteLog q = quote_for(o, "G-3.480");
    EXPECT_FALSE(q.inputs.mid);
    EXPECT_FALSE(q.target.bid);
    EXPECT_FALSE(q.target.ask);
    for (const auto& p : actions_of<PlaceOrder>(o)) {
        EXPECT_NE(p.market, "G-3.480");
    }
}

TEST(Strategy, MidAnchoredStillSkipsWhereTheModelDisagrees) {
    // The guard compares the model's fair (about 70c) with the market, not
    // the anchored fair (within w of the mid): 10c/20c is still skipped.
    Rig r(anchored());
    r.s.on_params(10, params(3.4825));
    const Output o = r.s.on_market(snapshot("G-3.480", {{1000, 10}}, {{2000, 10}}, 20));
    const auto skips = logs_of<SkipLog>(o);
    ASSERT_EQ(skips.size(), 1u);
    EXPECT_TRUE(skips[0].skipping);
    EXPECT_GT(skips[0].fair, 6000) << "the model's fair";
}

TEST(Strategy, LiveAnchorTakesOurOwnOrdersOffTheBook) {
    // Live, the book carries our acknowledged orders. Our G-3.480 bid alone
    // at the top must not move the anchor; in a replay nothing is taken off.
    for (const bool own : {true, false}) {
        Rig r(anchored(own));
        Output o = r.s.on_params(10, params(3.4825));
        const PlaceOrder* bid = nullptr;
        const auto places = actions_of<PlaceOrder>(o);
        for (const auto& p : places) {
            if (p.market == "G-3.480" && p.side == Side::kBuy) {
                bid = &p;
            }
        }
        ASSERT_NE(bid, nullptr);
        r.s.on_exec(exec_report(ExecKind::kAck, bid->client_id, bid->market, 15));
        // The book now shows our bid on top (5 contracts), others at 50c and 90c.
        o = r.s.on_market(
            snapshot("G-3.480", {{bid->price, bid->size}, {5000, 10}}, {{9000, 10}}, 20));
        const auto qs = logs_of<QuoteLog>(o);
        const Price others = 7000, with_ours = (bid->price + 9000) / 2;
        if (own) {
            // others' mid is unchanged at 70c: the target does not move.
            EXPECT_TRUE(std::none_of(qs.begin(), qs.end(), [](const QuoteLog& q) {
                return q.market == "G-3.480";
            })) << "anchored to our own bid";
        } else {
            ASSERT_NE(with_ours, others);
            EXPECT_EQ(quote_for(o, "G-3.480").inputs.mid, with_ours);
        }
    }
}

}  // namespace
}  // namespace mm
