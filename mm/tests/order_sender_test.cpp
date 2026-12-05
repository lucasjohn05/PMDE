#include "io/order_sender.h"

#include <gtest/gtest.h>

#include "mock_kalshi.h"
#include "test_keys.h"

namespace mm::io {
namespace {

using namespace std::chrono_literals;

struct SenderRig {
    test::TestKey key;
    test::MockKalshi kalshi;
    LiveQueue q{100};
    KalshiRest rest{kalshi.base_url(), Signer({"id", key.path()}), OrderPermission::kAllowOrders,
                    system_clock_ms, 2000};
    OrderSender sender{rest, q};

    LiveEvent next() {
        auto e = q.pop_for(2s);
        if (!e) {
            throw std::runtime_error("no report");
        }
        return std::move(*e);
    }
};

const PlaceOrder kOrder{"mm1-1", "M", Side::kBuy, 4000, 5};

TEST(OrderSender, AckCarriesTheOrderId) {
    SenderRig r;
    r.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 201,
                   R"({"order_id":"ord-9","client_order_id":"mm1-1","fill_count":"0.00",
                       "remaining_count":"5.00"})");
    r.sender.start();
    r.sender.submit(SendPlace{kOrder});
    const auto rep = std::get<SenderReport>(r.next());
    EXPECT_EQ(rep.report.kind, ExecKind::kAck);
    EXPECT_EQ(rep.report.client_id, "mm1-1");
    EXPECT_EQ(rep.order_id, "ord-9");
}

TEST(OrderSender, RefusedOrderIsARejectUnknownOutcomeIsFatal) {
    SenderRig r;
    r.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 400,
                   R"({"error":{"code":"invalid_order"}})");
    r.sender.send_one(SendPlace{kOrder});
    const auto rep = std::get<SenderReport>(r.next());
    EXPECT_EQ(rep.report.kind, ExecKind::kReject);
    EXPECT_NE(rep.report.reason.find("invalid_order"), std::string::npos);

    SenderRig s;
    s.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 503, "{}");
    s.sender.send_one(SendPlace{kOrder});
    EXPECT_TRUE(std::holds_alternative<SenderFatal>(s.next())) << "a 5xx may have placed it";
}

TEST(OrderSender, TimeoutIsFatal) {
    test::TestKey key;
    LiveQueue q(10);
    // Nothing listens on port 9 of localhost: the connect fails.
    KalshiRest rest("http://127.0.0.1:9/trade-api/v2", Signer({"id", key.path()}),
                    OrderPermission::kAllowOrders, system_clock_ms, 500);
    OrderSender sender(rest, q);
    sender.send_one(SendPlace{kOrder});
    const auto e = q.pop_for(1s);
    ASSERT_TRUE(e);
    EXPECT_TRUE(std::holds_alternative<SenderFatal>(*e));
    sender.send_one(SendCancel{"mm1-1", "ord-9", "M"});
    const auto c = q.pop_for(1s);
    ASSERT_TRUE(c);
    EXPECT_EQ(std::get<SenderReport>(*c).report.kind, ExecKind::kCancelReject)
        << "a failed cancel leaves the order counted; the strategy cancels again";
}

TEST(OrderSender, Cancels) {
    SenderRig r;
    r.kalshi.route("DELETE /trade-api/v2/portfolio/events/orders/ord-1", 200,
                   R"({"order_id":"ord-1","reduced_by":"5.00"})");
    r.kalshi.route("DELETE /trade-api/v2/portfolio/events/orders/ord-2", 404,
                   R"({"error":{"code":"not_found"}})");
    r.kalshi.route("DELETE /trade-api/v2/portfolio/events/orders/ord-3", 400,
                   R"({"error":{"code":"bad"}})");
    r.sender.send_one(SendCancel{"a", "ord-1", "M"});
    r.sender.send_one(SendCancel{"b", "ord-2", "M"});
    r.sender.send_one(SendCancel{"c", "ord-3", "M"});
    EXPECT_EQ(std::get<SenderReport>(r.next()).report.kind, ExecKind::kCancelAck);
    EXPECT_EQ(std::get<SenderReport>(r.next()).report.kind, ExecKind::kCancelAck)
        << "404: nothing rests";
    EXPECT_EQ(std::get<SenderReport>(r.next()).report.kind, ExecKind::kCancelReject);
}

TEST(OrderSender, ReadOnlyClientIsFatalAndSendsNothing) {
    test::TestKey key;
    test::MockKalshi kalshi;
    LiveQueue q(10);
    KalshiRest rest(kalshi.base_url(), Signer({"id", key.path()}), OrderPermission::kReadOnly);
    OrderSender sender(rest, q);
    sender.send_one(SendPlace{kOrder});
    EXPECT_TRUE(std::holds_alternative<SenderFatal>(*q.pop_for(1s)));
    EXPECT_TRUE(kalshi.seen().empty());
}

TEST(OrderSender, StopSendsQueuedCancelsAndDropsQueuedOrders) {
    SenderRig r;
    r.kalshi.route("DELETE /trade-api/v2/portfolio/events/orders/ord-1", 200,
                   R"({"order_id":"ord-1","reduced_by":"5.00"})");
    r.sender.submit(SendPlace{kOrder});
    r.sender.submit(SendCancel{"a", "ord-1", "M"});
    // Stopping before the thread runs: it starts with both still queued.
    r.sender.stop();
    r.sender.start();
    r.sender.stop();
    std::size_t posts = 0, deletes = 0;
    for (const auto& req : r.kalshi.seen()) {
        posts += req.method == "POST" ? 1 : 0;
        deletes += req.method == "DELETE" ? 1 : 0;
    }
    EXPECT_EQ(deletes, 1u);
    EXPECT_EQ(posts, 0u);
    EXPECT_EQ(r.sender.dropped(), 1u);
    EXPECT_EQ(std::get<SenderReport>(r.next()).report.kind, ExecKind::kCancelAck);
}

TEST(OrderSender, WaitsForTheRateLimit) {
    SenderRig r;
    r.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 201, R"({"order_id":"x"})");
    SenderOptions slow;
    slow.tokens_per_second = 20;  // two orders a second
    OrderSender sender(r.rest, r.q, slow);
    const TimeMs t0 = system_clock_ms();
    for (int i = 0; i < 4; ++i) {
        sender.send_one(SendPlace{kOrder});
    }
    // The bucket starts with 2 orders' worth; the next 2 wait 0.5 s each.
    EXPECT_GE(system_clock_ms() - t0, 900);
}

}  // namespace
}  // namespace mm::io
