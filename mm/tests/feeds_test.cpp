#include "io/feeds.h"

#include <gtest/gtest.h>

#include "io/rate_limit.h"

namespace mm::io {
namespace {

using namespace std::chrono_literals;

std::vector<LiveEvent> drain(LiveQueue& q) {
    std::vector<LiveEvent> out;
    while (auto e = q.pop_for(0ms)) {
        out.push_back(std::move(*e));
    }
    return out;
}

std::string snap(const std::string& m, int seq) {
    return R"({"type":"orderbook_snapshot","sid":1,"seq":)" + std::to_string(seq) +
           R"(,"msg":{"market_ticker":")" + m + R"(","yes_dollars_fp":[["0.4000","10.00"]]}})";
}
std::string delta(const std::string& m, int seq) {
    return R"({"type":"orderbook_delta","sid":1,"seq":)" + std::to_string(seq) +
           R"(,"msg":{"market_ticker":")" + m +
           R"(","price_dollars":"0.4000","delta_fp":"1.00","side":"yes"}})";
}

int count_stale(const std::vector<LiveEvent>& es) {
    int n = 0;
    for (const auto& e : es) {
        if (const auto* m = std::get_if<MarketEvent>(&e)) {
            n += std::holds_alternative<BookStale>(*m) ? 1 : 0;
        }
    }
    return n;
}

TEST(BoundedQueue, DataIsBoundedControlIsNot) {
    BoundedQueue<int> q(2);
    EXPECT_TRUE(q.try_push(1));
    EXPECT_TRUE(q.try_push(2));
    EXPECT_FALSE(q.try_push(3));
    q.push_control(4);
    EXPECT_EQ(q.size(), 3u);
    EXPECT_EQ(q.pop_for(0ms), 1);
    EXPECT_EQ(q.pop_for(0ms), 2);
    EXPECT_EQ(q.pop_for(0ms), 4) << "one FIFO: control keeps its place";
    EXPECT_FALSE(q.pop_for(1ms));
}

TEST(TokenBucket, KalshiWriteBudget) {
    TokenBucket b(100, 0);  // 100 tokens a second, starts full
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(b.try_take(10, 0));  // ten orders
    }
    EXPECT_FALSE(b.try_take(2, 0));
    EXPECT_EQ(b.wait_ms(10, 0), 100);
    EXPECT_TRUE(b.try_take(2, 20));  // 20 ms later: 2 tokens
    EXPECT_EQ(b.wait_ms(10, 20), 100);
    EXPECT_TRUE(b.try_take(100, 5000)) << "refills to a full second, no more";
    EXPECT_FALSE(b.try_take(1, 5000));
}

struct FeedRig {
    LiveQueue q{100};
    std::vector<std::string> resyncs;
    MarketFeed feed{{"A", "B"}, q, [this](const std::string& r) { resyncs.push_back(r); }, 1000};
};

TEST(MarketFeed, BooksFlowWhileSeqIsContiguous) {
    FeedRig r;
    r.feed.on_open(0);
    r.feed.on_text(snap("A", 1), 1);
    r.feed.on_text(snap("B", 2), 1);
    r.feed.on_text(delta("A", 3), 1);
    r.feed.on_text(R"({"type":"subscribed","id":1,"msg":{"channel":"orderbook_delta","sid":1}})",
                   1);
    r.feed.on_text(snap("OTHER", 4), 1);  // not ours: ignored, seq still counted
    const auto es = drain(r.q);
    ASSERT_EQ(es.size(), 4u);  // up, 2 snapshots, 1 delta
    EXPECT_TRUE(std::get<FeedStatus>(es[0]).up);
    EXPECT_TRUE(r.resyncs.empty());
}

TEST(MarketFeed, SeqGapMakesEveryBookStaleAndResyncs) {
    FeedRig r;
    r.feed.on_open(0);
    r.feed.on_text(snap("A", 1), 1);
    r.feed.on_text(delta("A", 3), 2);  // 2 is missing
    r.feed.on_text(delta("A", 4), 3);  // the rest of the session is ignored
    const auto es = drain(r.q);
    EXPECT_EQ(count_stale(es), 2);
    EXPECT_EQ(r.resyncs, std::vector<std::string>{"seq_gap"});
    EXPECT_FALSE(std::get<FeedStatus>(es[2]).up);
    // The supervisor ends the session; the loss is not reported twice.
    r.feed.on_lost("seq_gap", 4);
    EXPECT_EQ(count_stale(drain(r.q)), 0);
    // A new session starts clean.
    r.feed.on_open(5);
    r.feed.on_text(snap("A", 1), 6);
    EXPECT_EQ(drain(r.q).size(), 2u);
}

TEST(MarketFeed, FullQueueDropsCountsAndMarksStale) {
    LiveQueue q(3);  // capacity counts every waiting item, control ones too
    std::vector<std::string> resyncs;
    MarketFeed feed({"A", "B"}, q, [&](const std::string& r) { resyncs.push_back(r); });
    feed.on_open(0);
    feed.on_text(snap("A", 1), 1);
    feed.on_text(snap("B", 2), 1);
    feed.on_text(delta("A", 3), 1);  // full: dropped
    EXPECT_EQ(feed.drops(), 1u);
    EXPECT_EQ(resyncs, std::vector<std::string>{"dropped"});
    const auto es = drain(q);
    // up, snapA, snapB, then down and a stale per book, after the data.
    ASSERT_EQ(es.size(), 6u);
    EXPECT_TRUE(std::holds_alternative<BookSnapshot>(std::get<MarketEvent>(es[2])));
    EXPECT_EQ(std::get<FeedStatus>(es[3]).reason, "dropped");
    EXPECT_EQ(std::get<FeedStatus>(es[3]).drops, 1u);
    EXPECT_EQ(count_stale(es), 2);
}

TEST(MarketFeed, LostConnectionAndSnapshotTimeout) {
    FeedRig r;
    r.feed.on_open(0);
    r.feed.on_text(snap("A", 1), 1);
    r.feed.on_tick(500);
    EXPECT_TRUE(r.resyncs.empty());
    r.feed.on_tick(1001);  // B never had a snapshot
    EXPECT_EQ(r.resyncs, std::vector<std::string>{"snapshot_timeout"});
    EXPECT_EQ(count_stale(drain(r.q)), 2);
    r.feed.on_open(2000);
    r.feed.on_lost("closed 1006", 2500);
    EXPECT_EQ(count_stale(drain(r.q)), 2);
    r.feed.on_lost("error 0 connect failed", 3000);  // a failed dial: status only
    const auto es = drain(r.q);
    ASSERT_EQ(es.size(), 1u);
    EXPECT_FALSE(std::get<FeedStatus>(es[0]).up);
}

TEST(MarketFeed, BadMessageOrVenueErrorLosesTheSession) {
    FeedRig r;
    r.feed.on_open(0);
    r.feed.on_text("garbage", 1);
    EXPECT_EQ(r.resyncs, std::vector<std::string>{"invalid_message"});
    r.feed.on_open(2);
    r.feed.on_text(R"({"type":"error","id":1,"msg":{"code":8,"msg":"Unknown channel"}})", 3);
    ASSERT_EQ(r.resyncs.size(), 2u);
    EXPECT_NE(r.resyncs[1].find("Unknown channel"), std::string::npos);
}

TEST(UserFeed, FillsAreNeverDroppedAndAreDeduplicated) {
    LiveQueue q(1);
    std::vector<std::string> resyncs;
    UserFeed feed(q, [&](const std::string& r) { resyncs.push_back(r); });
    feed.on_open(0);
    const std::string fill =
        R"({"type":"fill","sid":1,"msg":{"trade_id":"T1","order_id":"o","client_order_id":"c",
            "market_ticker":"A","book_side":"bid","yes_price_dollars":"0.40","count_fp":"1.00",
            "fee_cost":"0.010000","ts_ms":1}})";
    feed.on_text(fill, 1);
    feed.on_text(fill, 2);  // a replay after reconnect: once only
    feed.on_text(R"({"type":"user_order","sid":2,"msg":{"order_id":"o","client_order_id":"c",
                     "ticker":"A","status":"executed"}})",
                 3);
    const auto es = drain(q);
    ASSERT_EQ(es.size(), 3u) << "past the data capacity of 1";
    EXPECT_TRUE(std::holds_alternative<WsFill>(es[1]));
    EXPECT_TRUE(std::holds_alternative<WsUserOrder>(es[2]));
    feed.on_text(R"({"type":"fill","msg":{"trade_id":"T2"}})", 4);  // unreadable fill
    EXPECT_EQ(resyncs.size(), 1u);
    EXPECT_FALSE(std::get<FeedStatus>(drain(q).at(0)).up);
}

}  // namespace
}  // namespace mm::io
