#include "app/live_loop.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>

#include "test_util.h"

namespace mm::app {
namespace {

using test::snapshot;

ModelParams params() {
    ModelParams p;
    p.event = "G";
    p.mean = 3.4825;
    p.sigma = 0.004;
    return p;
}

struct Rig {
    std::ostringstream log_text;
    log::EventLog log{log_text};
    Strategy s{test::strategy_config()};  // order prefix "mm"
    std::vector<io::SendAction> sent;
    std::map<std::string, SizeCenti> exchange_positions;
    std::optional<LiveLoop> loop;

    explicit Rig(bool dry_run, std::string kill_file = "") {
        s.add_rung(0, "G-3.480", 34800);
        s.add_rung(0, "G-3.485", 34850);
        s.on_params(0, params());
        LiveConfig cfg;
        cfg.dry_run = dry_run;
        cfg.fees = test::gas_fees();
        cfg.kill_file = std::move(kill_file);
        cfg.sim.latency_ms = 100;
        cfg.order_prefix = "mm";
        cfg.cancel_wait_ms = 5000;
        if (dry_run) {
            loop.emplace(s, log, cfg, LiveLoop::Send{}, LiveLoop::Positions{});
        } else {
            loop.emplace(
                s, log, cfg, [this](io::SendAction a) { sent.push_back(std::move(a)); },
                [this] { return exchange_positions; });
        }
        loop->start(0);
    }

    void books(TimeMs ts) {
        loop->handle(MarketEvent{snapshot("G-3.480", {{5000, 10}}, {{9000, 10}}, ts)}, ts);
        loop->handle(MarketEvent{snapshot("G-3.485", {{1000, 10}}, {{5000, 10}}, ts)}, ts);
    }

    template <typename T>
    std::vector<T> sent_of() const {
        std::vector<T> out;
        for (const auto& a : sent) {
            if (const auto* x = std::get_if<T>(&a)) {
                out.push_back(*x);
            }
        }
        return out;
    }

    // Acks every order sent so far, with order id "oid-<client id>".
    void ack_all(TimeMs ts) {
        for (const auto& p : sent_of<io::SendPlace>()) {
            loop->handle(
                io::SenderReport{exec_report(ExecKind::kAck, p.order.client_id, p.order.market, ts),
                                 "oid-" + p.order.client_id},
                ts);
        }
    }
};

TEST(LiveLoop, DryRunSendsNothingAndFillsFromLiveTrades) {
    Rig r(true);
    r.books(1000);
    EXPECT_EQ(r.s.orders().orders().size(), 4u);
    r.loop->tick(1200);  // the simulated acks land
    // Fair on G-3.480 is about 73c; our bid rests under the 90c ask.
    const WorkingOrder* bid = r.s.orders().active("G-3.480", Side::kBuy);
    ASSERT_NE(bid, nullptr);
    EXPECT_EQ(bid->state, WorkingOrder::State::kLive);
    r.loop->handle(MarketEvent{Trade{"G-3.480", 1300, bid->price, 300, TakerSide::kSellYes}}, 1300);
    EXPECT_EQ(r.s.inventory().position("G-3.480").yes_centi, 300);
    // Fills and order updates from Kalshi are not ours in a dry run.
    io::WsFill f;
    f.market = "G-3.480";
    f.count = 100;
    r.loop->handle(f, 1400);
    EXPECT_EQ(r.s.inventory().position("G-3.480").yes_centi, 300);
}

TEST(LiveLoop, LiveStartsHaltedAndQuotesOnlyAfterPositionsReconcile) {
    Rig r(false);
    r.books(1000);
    EXPECT_TRUE(r.sent.empty()) << "halted until the user feed is up";
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    EXPECT_FALSE(r.s.halted());
    const auto places = r.sent_of<io::SendPlace>();
    ASSERT_EQ(places.size(), 4u);
    for (const auto& p : places) {
        EXPECT_EQ(p.order.client_id.rfind("mm-", 0), 0u);
    }
}

TEST(LiveLoop, UserFeedLossHaltsAndAMismatchOnReconnectKills) {
    Rig r(false);
    r.books(1000);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    r.ack_all(1200);
    r.sent.clear();
    r.loop->handle(io::FeedStatus{"user", false, "closed 1006", 0, 1300}, 1300);
    EXPECT_TRUE(r.s.halted());
    const auto cancels = r.sent_of<io::SendCancel>();
    ASSERT_EQ(cancels.size(), 4u);
    EXPECT_EQ(cancels[0].order_id, "oid-" + cancels[0].client_id);
    // While we could not see fills, one happened: Kalshi says we hold 5.
    r.exchange_positions["G-3.480"] = 500;
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1400}, 1400);
    EXPECT_TRUE(r.s.killed());
    EXPECT_NE(r.log_text.str().find("positions do not reconcile on G-3.480"), std::string::npos);
}

TEST(LiveLoop, ACancelWaitsForTheOrderId) {
    Rig r(false);
    r.books(1000);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    const auto places = r.sent_of<io::SendPlace>();
    r.sent.clear();
    r.loop->request_kill();
    r.loop->tick(1150);
    EXPECT_TRUE(r.s.killed());
    EXPECT_TRUE(r.sent.empty()) << "no order id yet: nothing to cancel with";
    r.loop->handle(io::SenderReport{exec_report(ExecKind::kAck, places[0].order.client_id,
                                                places[0].order.market, 1200),
                                    "oid-1"},
                   1200);
    const auto cancels = r.sent_of<io::SendCancel>();
    ASSERT_EQ(cancels.size(), 1u);
    EXPECT_EQ(cancels[0].order_id, "oid-1");
    // A reject drops its waiting cancel.
    r.loop->handle(io::SenderReport{exec_report(ExecKind::kReject, places[1].order.client_id,
                                                places[1].order.market, 1300),
                                    ""},
                   1300);
    for (std::size_t i : {2u, 3u}) {
        r.loop->handle(io::SenderReport{exec_report(ExecKind::kAck, places[i].order.client_id,
                                                    places[i].order.market, 1400),
                                        "oid-" + std::to_string(i)},
                       1400);
    }
    EXPECT_EQ(r.sent_of<io::SendCancel>().size(), 3u) << "the rejected one is not cancelled";
}

TEST(LiveLoop, FeedFillsReachTheInventory) {
    Rig r(false);
    r.books(1000);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    r.ack_all(1200);
    const auto place = r.sent_of<io::SendPlace>().at(0).order;
    io::WsFill f;
    f.trade_id = "t1";
    f.order_id = "oid-" + place.client_id;  // no client_order_id: found by order id
    f.market = place.market;
    f.side = place.side;
    f.yes_price = place.price;
    f.count = 37;
    f.fee = 100;
    r.loop->handle(f, 1300);
    const SizeCenti sign = place.side == Side::kBuy ? 1 : -1;
    EXPECT_EQ(r.s.inventory().position(place.market).yes_centi, sign * 37);
    EXPECT_EQ(r.s.orders().open_centi(place.market, place.side), 463);
    f.market = "SOMETHING-ELSE";
    r.loop->handle(f, 1400);
    EXPECT_EQ(r.s.inventory().positions().size(), 1u);
}

TEST(LiveLoop, EveryRealFillIsCheckedAgainstOurFeeModel) {
    Rig r(false);
    r.books(1000);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    io::WsFill f;
    f.trade_id = "t1";
    f.market = "G-3.480";
    f.yes_price = 4000;
    f.count = 1000;
    f.is_taker = false;
    f.fee = 0;  // quadratic: no maker fee
    r.loop->handle(f, 1200);
    f.trade_id = "t2";
    f.is_taker = true;
    f.fee = 1700;  // we expect 0.07 x 10 x 0.4 x 0.6 = 16.8c -> 17c
    r.loop->handle(f, 1300);
    f.trade_id = "t3";
    f.fee = 1680;  // exact to the 1e-4 dollar: our cent rounding disagrees
    r.loop->handle(f, 1400);
    const std::string log = r.log_text.str();
    EXPECT_NE(log.find(R"("expected_e4":0,"fee_e4":0,"kind":"fee_check","maker":true)"),
              std::string::npos);
    EXPECT_NE(log.find(R"("expected_e4":1700,"fee_e4":1700,"kind":"fee_check","maker":false)"),
              std::string::npos);
    EXPECT_NE(
        log.find(
            R"("expected_e4":1700,"fee_e4":1680,"kind":"fee_check","maker":false,"market":"G-3.480","ok":false)"),
        std::string::npos);
    EXPECT_EQ(r.s.inventory().fees(), 1700 + 1680) << "the inventory books Kalshi's fee";
}

TEST(LiveLoop, OrphanedOrderOfOursIsCancelled) {
    Rig r(false);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    io::WsUserOrder u{"oid-x", "mm-77", "G-3.480", "resting", 500, 1200};
    r.loop->handle(u, 1200);
    const auto cancels = r.sent_of<io::SendCancel>();
    ASSERT_EQ(cancels.size(), 1u);
    EXPECT_EQ(cancels[0].order_id, "oid-x");
    // Someone else's order (a manual one) is left alone.
    r.loop->handle(io::WsUserOrder{"oid-y", "manual-1", "G-3.480", "resting", 100, 1300}, 1300);
    EXPECT_EQ(r.sent_of<io::SendCancel>().size(), 1u);
}

TEST(LiveLoop, SenderFatalKills) {
    Rig r(false);
    r.loop->handle(io::SenderFatal{"order mm-1 outcome unknown: timeout", 5}, 5);
    EXPECT_TRUE(r.s.killed());
}

TEST(LiveLoop, KillFileAndFinish) {
    char name[] = "/tmp/mm_kill_XXXXXX";
    const int fd = mkstemp(name);
    ASSERT_GE(fd, 0);
    close(fd);
    std::remove(name);
    Rig r(true, name);
    r.books(1000);
    r.loop->tick(1100);
    EXPECT_FALSE(r.s.killed());
    std::ofstream(name).put('x');
    r.loop->tick(1200);
    EXPECT_TRUE(r.s.killed());
    EXPECT_FALSE(r.loop->finished(1200)) << "cancels in flight";
    r.loop->tick(1400);  // the simulated cancel acks land
    EXPECT_TRUE(r.loop->finished(1400));
    std::remove(name);
}

TEST(LiveLoop, GivesUpWaitingForCancels) {
    Rig r(false);
    r.books(1000);
    r.loop->handle(io::FeedStatus{"user", true, "", 0, 1100}, 1100);
    r.ack_all(1150);
    r.loop->request_kill();
    r.loop->tick(1200);
    EXPECT_FALSE(r.loop->finished(1300));
    EXPECT_TRUE(r.loop->finished(1200 + 5000)) << "cancel_wait_ms";
}

}  // namespace
}  // namespace mm::app
