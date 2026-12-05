#include "core/quoter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>

#include "core/consistency.h"
#include "test_util.h"

namespace mm {
namespace {

using test::snapshot;

// A ladder of n rungs whose books are trusted and empty, so they
// constrain nothing.
Ladder empty_ladder(int n) {
    Ladder l;
    for (int i = 0; i < n; ++i) {
        const std::string m = "R" + std::to_string(i);
        l.add_rung(m, 34800 + 50 * i);
        l.apply(snapshot(m, {}, {}));
    }
    return l;
}

// Quotable fairs with a 2c calibration error: a 2c half-spread.
std::vector<StrikeFair> fairs(std::vector<Price> f, double error = 0.02) {
    std::vector<StrikeFair> out;
    for (Price p : f) {
        StrikeFair s;
        s.p_raw = s.p_above = p / 10000.0;
        s.fair = p;
        s.calibration_error = error;
        out.push_back(s);
    }
    return out;
}

TEST(Quoter, SymmetricAroundFairOnTheTick) {
    Ladder l = empty_ladder(2);
    const auto f = fairs({5050, 5000});
    const std::vector<SizeCenti> pos{0, 0};
    auto q = make_quotes(l, f, pos, 0, QuoterConfig{});
    // 5050 +/- 200 is 4850 / 5250: rounded away from fair, to 4800 / 5300.
    EXPECT_EQ(q[0].bid, 4800);
    EXPECT_EQ(q[0].ask, 5300);
    EXPECT_EQ(q[1].bid, 4800);
    EXPECT_EQ(q[1].ask, 5200);
    EXPECT_EQ(q[0].size, 5);
}

TEST(Quoter, WidthIsTheCalibrationErrorWithAFloor) {
    QuoterConfig cfg;  // 1c floor, k = 1
    StrikeFair f = fairs({5000}, 0.0316)[0];
    EXPECT_EQ(half_spread(f, cfg), 316);
    cfg.calibration_error_mult = 2.0;
    EXPECT_EQ(half_spread(f, cfg), 632);
    f.calibration_error = 0.0027;  // a wing: 0.27c, under the floor
    EXPECT_EQ(half_spread(f, cfg), 100);
    cfg.min_half_spread = 300;
    EXPECT_EQ(half_spread(f, cfg), 300);

    Ladder l = empty_ladder(1);
    const std::vector<SizeCenti> pos{0};
    auto q = make_quotes(l, fairs({5000}, 0.0316), pos, 0, QuoterConfig{});
    EXPECT_EQ(q[0].half_spread, 316);
    EXPECT_EQ(q[0].bid, 4600);  // floor(5000 - 316 = 4684) to the tick
    EXPECT_EQ(q[0].ask, 5400);  // ceil(5316)
}

TEST(Quoter, NoQuotesWithoutAForecastOrOutsideTheFittedRange) {
    Ladder l = empty_ladder(3);
    auto f = fairs({7000, 5000, 3000});
    f[0].why = NoFair::kOutsideFittedRange;
    f[2].why = NoFair::kNoForecast;
    const std::vector<SizeCenti> pos{0, 0, 0};
    const auto q = make_quotes(l, f, pos, 0, QuoterConfig{});
    EXPECT_FALSE(q[0].bid);
    EXPECT_FALSE(q[0].ask);
    EXPECT_EQ(q[1].bid, 4800);
    EXPECT_EQ(q[1].ask, 5200);
    EXPECT_FALSE(q[2].bid);
    EXPECT_FALSE(q[2].ask);
}

TEST(Quoter, InventorySkewsTheReservation) {
    Ladder l = empty_ladder(2);
    const auto f = fairs({6000, 4000});
    // Long 5 on rung 0, ladder net +5: rung 0 moves down 5*20 + 5*5 = 125,
    // rung 1 by the ladder term only, 25.
    const std::vector<SizeCenti> pos{500, 0};
    auto q = make_quotes(l, f, pos, 500, QuoterConfig{});
    EXPECT_EQ(q[0].skew, -125);
    EXPECT_EQ(q[0].bid, 5600);  // floor(5875 - 200 = 5675)
    EXPECT_EQ(q[0].ask, 6100);  // ceil(5875 + 200 = 6075)
    EXPECT_EQ(q[1].skew, -25);
    EXPECT_EQ(q[1].bid, 3700);  // floor(3775)
    EXPECT_EQ(q[1].ask, 4200);  // ceil(4175)
}

TEST(Quoter, MarketGapIsWhatTheBookProves) {
    auto gap = [](std::vector<test::PxSz> bids, std::vector<test::PxSz> asks, Price fair) {
        OrderBook b;
        b.apply(snapshot("M", std::move(bids), std::move(asks)));
        return market_gap(b, fair);
    };
    // Two-sided: |fair - mid|. 26DEC05's 3.480: fair 86c, book 24c/36c.
    MarketGap g = gap({{2400, 1}}, {{3600, 1}}, 8600);
    EXPECT_EQ(g.mid, 3000);
    EXPECT_EQ(g.gap, 5600);
    EXPECT_EQ(gap({{2400, 1}}, {{3600, 1}}, 2000).gap, 1000) << "fair below the mid";
    // Bid only: the mid is at least the bid.
    g = gap({{9700, 1}}, {}, 9000);
    EXPECT_FALSE(g.mid);
    EXPECT_EQ(g.bid, 9700);
    EXPECT_EQ(g.gap, 700) << "the market pays 97c for what we call 90c";
    EXPECT_EQ(gap({{9700, 1}}, {}, 9900).gap, 0) << "fair above a lone bid: no evidence";
    // Ask only: the mid is at most the ask.
    EXPECT_EQ(gap({}, {{300, 1}}, 2000).gap, 1700);
    EXPECT_EQ(gap({}, {{300, 1}}, 100).gap, 0);
    // An empty book proves nothing.
    EXPECT_EQ(gap({}, {}, 5000).gap, 0);
}

TEST(Quoter, NoQuotesOffAStaleBookAndNoneOutsideTheRange) {
    Ladder l = empty_ladder(3);
    l.apply(BookStale{"R1", 0, "dropped"});
    const auto f = fairs({9900, 5000, 50});
    const std::vector<SizeCenti> pos{0, 0, 0};
    auto q = make_quotes(l, f, pos, 0, QuoterConfig{});
    EXPECT_EQ(q[0].bid, 9700);
    EXPECT_FALSE(q[0].ask) << "an ask above 99c is not quoted";
    EXPECT_FALSE(q[1].bid);
    EXPECT_FALSE(q[1].ask);
    EXPECT_FALSE(q[2].bid) << "a bid below 1c is not quoted";
    EXPECT_EQ(q[2].ask, 300);
}

TEST(Quoter, NeverCrossesTheBook) {
    Ladder l;
    l.add_rung("R0", 34800);
    l.apply(snapshot("R0", {{5300, 10}}, {{4700, 10}}));  // the market is far off our fair
    const auto f = fairs({5000});
    const std::vector<SizeCenti> pos{0};
    auto q = make_quotes(l, f, pos, 0, QuoterConfig{});
    EXPECT_EQ(q[0].bid, 4600);  // under the 47c ask, not at our 48c
    EXPECT_EQ(q[0].ask, 5400);  // over the 53c bid, not at our 52c
}

TEST(Quoter, MonotoneAcrossTheLadder) {
    Ladder l = empty_ladder(3);
    // Inventory makes rung 1's reservation jump above rung 0's: short 20 on
    // rung 1 lifts it by 400.
    const auto f = fairs({5000, 4900, 4000});
    const std::vector<SizeCenti> pos{0, -2000, 0};
    auto q = make_quotes(l, f, pos, 0, QuoterConfig{});
    // Rung 1 alone: 5300 +/- 200 -> 5100 / 5500. Its bid is lowered to
    // rung 0's (4800); rung 0's ask is raised to rung 1's (5500).
    EXPECT_EQ(q[1].bid, 4800);
    EXPECT_EQ(q[1].ask, 5500);
    EXPECT_EQ(q[0].ask, 5500);
    EXPECT_EQ(q[0].bid, 4800);
}

// The property the whole design rests on: whatever the fair values,
// widths, inventory and books, our own quotes never form a ladder
// violation, checked with the same function that checks the market's.
TEST(Quoter, OurQuotesNeverContradictEachOther) {
    std::mt19937 rng(11);
    std::uniform_int_distribution<int> fair(0, 10000), err(0, 800), pos(-3000, 3000), coin(0, 3);
    for (int trial = 0; trial < 2000; ++trial) {
        const int n = 2 + trial % 15;
        Ladder market;
        std::vector<Price> raw;
        for (int i = 0; i < n; ++i) {
            raw.push_back(fair(rng));
        }
        std::sort(raw.rbegin(), raw.rend());  // a model's fairs fall with the strike
        std::vector<StrikeFair> f;
        std::vector<SizeCenti> p;  // hundredths: fractional positions too
        SizeCenti net = 0;
        for (int i = 0; i < n; ++i) {
            const std::string m = "R" + std::to_string(i);
            market.add_rung(m, 30000 + 50 * i);
            if (coin(rng) == 0) {
                market.apply(BookStale{m, 0, "x"});
            } else {
                const Price b = 100 * (1 + fair(rng) % 98);
                market.apply(snapshot(m, {{b, 5}}, {{b + 100 * (1 + coin(rng)), 5}}));
            }
            StrikeFair sf;
            sf.fair = raw[static_cast<std::size_t>(i)];
            sf.calibration_error = err(rng) / 1e4;
            if (coin(rng) == 0) {
                sf.why = NoFair::kOutsideFittedRange;  // some rungs are not quoted at all
            }
            f.push_back(sf);
            p.push_back(pos(rng));
            net += p.back();
        }
        const auto q = make_quotes(market, f, p, net, QuoterConfig{});
        Ladder ours;
        for (int i = 0; i < n; ++i) {
            const auto& t = q[static_cast<std::size_t>(i)];
            const std::string m = "R" + std::to_string(i);
            ours.add_rung(m, 30000 + 50 * i);
            std::vector<test::PxSz> bids, asks;
            if (t.bid) {
                bids.push_back({*t.bid, 1});
                EXPECT_EQ(*t.bid % kTick, 0);
            }
            if (t.ask) {
                asks.push_back({*t.ask, 1});
                EXPECT_EQ(*t.ask % kTick, 0);
            }
            if (t.bid && t.ask) {
                EXPECT_LT(*t.bid, *t.ask);
            }
            ours.apply(snapshot(m, bids, asks));
        }
        ASSERT_TRUE(find_violations(ours, test::gas_fees()).empty()) << "trial " << trial;
    }
}

TEST(Quoter, AnchoredFairMovesTheMidTowardTheModel) {
    EXPECT_EQ(anchored_fair(5000, 7000, 0.2), 5400);
    EXPECT_EQ(anchored_fair(5000, 3000, 0.2), 4600);
    EXPECT_EQ(anchored_fair(5000, 7000, 0.0), 5000) << "w = 0: the market";
    EXPECT_EQ(anchored_fair(5000, 7000, 1.0), 7000) << "w = 1: the model";
    EXPECT_EQ(fair_mode_from("mid_anchored"), FairMode::kMidAnchored);
    EXPECT_EQ(fair_mode_from("model"), FairMode::kModel);
    EXPECT_FALSE(fair_mode_from("mid"));
}

TEST(Quoter, OthersMidTakesOurOrdersOff) {
    OrderBook b;
    b.apply(snapshot("M", {{6000, 5}, {5000, 10}}, {{8000, 10}}));
    EXPECT_EQ(others_mid(b, {}, {}), 7000);
    const std::vector<Quote> ours{{6000, 500}};  // the whole 60c level is ours
    EXPECT_EQ(others_mid(b, ours, {}), 6500);
    const std::vector<Quote> part{{6000, 300}};  // someone else is there too
    EXPECT_EQ(others_mid(b, part, {}), 7000);
    const std::vector<Quote> ask{{8000, 1000}};
    EXPECT_FALSE(others_mid(b, {}, ask)) << "only we offer: no mid";
}

}  // namespace
}  // namespace mm
