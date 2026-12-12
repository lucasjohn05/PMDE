#include "io/kalshi_rest.h"

#include <gtest/gtest.h>

#include "mock_kalshi.h"
#include "test_keys.h"

namespace mm::io {
namespace {

constexpr TimeMs kNow = 1796400000123;

struct RestRig {
    test::TestKey key;
    test::MockKalshi kalshi;

    KalshiRest client(OrderPermission p = OrderPermission::kReadOnly, bool credentials = true) {
        std::optional<Signer> signer;
        if (credentials) {
            signer.emplace(Credentials{"key-id", key.path()});
        }
        return KalshiRest(kalshi.base_url(), std::move(signer), p, [] { return kNow; }, 2000);
    }

    // The request was signed over timestamp + method + path, query excluded.
    void expect_signed(const test::SeenRequest& r) {
        ASSERT_EQ(r.headers.count("KALSHI-ACCESS-KEY"), 1u);
        EXPECT_EQ(r.headers.at("KALSHI-ACCESS-KEY"), "key-id");
        EXPECT_EQ(r.headers.at("KALSHI-ACCESS-TIMESTAMP"), std::to_string(kNow));
        const std::string path = r.uri.substr(0, r.uri.find('?'));
        EXPECT_TRUE(key.verify(std::to_string(kNow) + r.method + path,
                               r.headers.at("KALSHI-ACCESS-SIGNATURE")))
            << r.method << " " << r.uri;
    }
};

TEST(KalshiRest, Balance) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/portfolio/balance", 200,
                     R"({"balance": 12345, "balance_dollars": "123.45"})");
    EXPECT_EQ(rig.client().balance().cash, 12345 * kCent);
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].method, "GET");
    rig.expect_signed(seen[0]);
}

TEST(KalshiRest, PositionsFollowTheCursorAndSignWithoutTheQuery) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/portfolio/positions", 200,
                     R"({"market_positions": [{"ticker": "A", "position_fp": "5.00"},
                                              {"ticker": "B", "position_fp": "0.00"}],
                         "cursor": "c/1=="})");
    rig.kalshi.route("GET /trade-api/v2/portfolio/positions", 200,
                     R"({"market_positions": [{"ticker": "C", "position_fp": "-3.50"}],
                         "cursor": ""})");
    const auto p = rig.client().positions();
    ASSERT_EQ(p.size(), 2u);
    EXPECT_EQ(p[0].market, "A");
    EXPECT_EQ(p[0].position, 500);
    EXPECT_EQ(p[1].market, "C");
    EXPECT_EQ(p[1].position, -350);
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1].uri, "/trade-api/v2/portfolio/positions?limit=1000&cursor=c%2F1%3D%3D");
    rig.expect_signed(seen[0]);
    rig.expect_signed(seen[1]);
}

TEST(KalshiRest, SeriesEventAndFeeChangesArePublicLookups) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/events/G", 200,
                     R"({"event": {"event_ticker": "G", "series_ticker": "S", "markets": [{}]}})");
    rig.kalshi.route(
        "GET /trade-api/v2/series/S", 200,
        R"({"series": {"ticker": "S", "fee_type": "quadratic", "fee_multiplier": 1}})");
    rig.kalshi.route("GET /trade-api/v2/series/fee_changes", 200,
                     R"({"series_fee_change_arr": []})");
    rig.kalshi.route("GET /trade-api/v2/events/fee_changes", 200,
                     R"({"cursor": "", "event_fee_changes": []})");
    auto c = rig.client();
    const auto e = c.event("G");
    EXPECT_EQ(e["series_ticker"], "S");
    EXPECT_FALSE(e.contains("markets"));
    EXPECT_EQ(c.series("S")["series"]["fee_type"], "quadratic");
    EXPECT_TRUE(c.series_fee_changes("S")["series_fee_change_arr"].empty());
    EXPECT_TRUE(c.event_fee_changes("G")["event_fee_changes"].empty());
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 4u);
    EXPECT_EQ(seen[2].uri, "/trade-api/v2/series/fee_changes?series_ticker=S");
    EXPECT_EQ(seen[3].uri, "/trade-api/v2/events/fee_changes?limit=1000&event_ticker=G");
    for (const auto& r : seen) {
        EXPECT_EQ(r.headers.count("KALSHI-ACCESS-SIGNATURE"), 0u) << r.uri;
    }
}

TEST(KalshiRest, RestingOrdersOnAnEvent) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/portfolio/orders", 200,
                     R"({"orders": [{"order_id": "o1", "client_order_id": "mm1-1",
                                     "ticker": "G-3.480", "status": "resting"}],
                         "cursor": ""})");
    const auto o = rig.client().resting_orders("G");
    ASSERT_EQ(o.size(), 1u);
    EXPECT_EQ(o[0].order_id, "o1");
    EXPECT_EQ(o[0].client_order_id, "mm1-1");
    EXPECT_EQ(o[0].market, "G-3.480");
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].uri,
              "/trade-api/v2/portfolio/orders?status=resting&limit=1000&event_ticker=G");
    rig.expect_signed(seen[0]);
}

TEST(KalshiRest, EventMarketsArePublic) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/markets", 200, R"({"markets": [
        {"ticker": "KXAAAGASD-26DEC05-3.4550", "event_ticker": "KXAAAGASD-26DEC05",
         "strike_type": "greater", "floor_strike": 3.455, "status": "active", "result": "",
         "open_time": "2026-12-04T13:00:00Z", "close_time": "2026-12-05T04:59:00Z"},
        {"ticker": "KXAAAGASD-26DEC05-3.5000", "event_ticker": "KXAAAGASD-26DEC05",
         "strike_type": "greater", "floor_strike": 3.5, "status": "finalized", "result": "yes"}],
        "cursor": ""})");
    const auto m = rig.client(OrderPermission::kReadOnly, false).event_markets("KXAAAGASD-26DEC05");
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m[0].strike, 34550);
    EXPECT_EQ(m[0].strike_type, "greater");
    EXPECT_EQ(m[0].close_ms, 1796446740000);
    EXPECT_EQ(m[1].strike, 35000);
    EXPECT_EQ(m[1].result, "yes");
    const auto seen = rig.kalshi.seen();
    EXPECT_EQ(seen[0].uri, "/trade-api/v2/markets?limit=1000&event_ticker=KXAAAGASD-26DEC05");
    EXPECT_EQ(seen[0].headers.count("KALSHI-ACCESS-SIGNATURE"), 0u);
}

TEST(KalshiRest, NoCredentialsNoRequest) {
    RestRig rig;
    EXPECT_THROW(rig.client(OrderPermission::kReadOnly, false).balance(), std::runtime_error);
    EXPECT_TRUE(rig.kalshi.seen().empty());
}

TEST(KalshiRest, ErrorsCarryKalshisBody) {
    RestRig rig;
    rig.kalshi.route("GET /trade-api/v2/portfolio/balance", 401,
                     R"({"error": {"code": "authentication_error"}})");
    try {
        rig.client().balance();
        FAIL();
    } catch (const RestError& e) {
        EXPECT_EQ(e.status, 401);
        EXPECT_NE(e.body.find("authentication_error"), std::string::npos);
    }
}

TEST(KalshiRest, ReadOnlyClientNeverSendsAnOrder) {
    RestRig rig;
    rig.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 201, "{}");
    KalshiRest c = rig.client();
    EXPECT_FALSE(c.orders_allowed());
    EXPECT_THROW(c.create_order({"mm-1", "M", Side::kBuy, 4000, 5}), std::logic_error);
    EXPECT_THROW(c.cancel_order("oid", "M"), std::logic_error);
    EXPECT_TRUE(rig.kalshi.seen().empty());
}

TEST(KalshiRest, CreateOrder) {
    RestRig rig;
    rig.kalshi.route("POST /trade-api/v2/portfolio/events/orders", 201,
                     R"({"order_id": "ord-1", "client_order_id": "mm-1", "fill_count": "0.00",
                         "remaining_count": "5.00", "ts_ms": 1})");
    KalshiRest c = rig.client(OrderPermission::kAllowOrders);
    const auto a = c.create_order({"mm-1", "KXAAAGASD-26DEC05-3.4800", Side::kSell, 4100, 5});
    EXPECT_EQ(a.order_id, "ord-1");
    EXPECT_EQ(a.client_order_id, "mm-1");
    EXPECT_EQ(a.filled, 0);
    EXPECT_EQ(a.remaining, 500);
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 1u);
    rig.expect_signed(seen[0]);
    const auto body = nlohmann::json::parse(seen[0].body);
    EXPECT_EQ(body, (nlohmann::json{{"ticker", "KXAAAGASD-26DEC05-3.4800"},
                                    {"client_order_id", "mm-1"},
                                    {"side", "ask"},
                                    {"count", "5.00"},
                                    {"price", "0.4100"},
                                    {"self_trade_prevention_type", "taker_at_cross"},
                                    {"time_in_force", "good_till_canceled"},
                                    {"post_only", true}}));
}

TEST(KalshiRest, OrdersFailingLocalValidationAreNotSent) {
    RestRig rig;
    KalshiRest c = rig.client(OrderPermission::kAllowOrders);
    EXPECT_THROW(c.create_order({"bad id", "M", Side::kBuy, 4000, 5}), std::invalid_argument);
    EXPECT_THROW(c.create_order({std::string(65, 'a'), "M", Side::kBuy, 4000, 5}),
                 std::invalid_argument);
    EXPECT_THROW(c.create_order({"mm-1", "M", Side::kBuy, 4050, 5}), std::invalid_argument);
    EXPECT_THROW(c.create_order({"mm-1", "M", Side::kBuy, 0, 5}), std::invalid_argument);
    EXPECT_THROW(c.create_order({"mm-1", "M", Side::kBuy, 10000, 5}), std::invalid_argument);
    EXPECT_THROW(c.create_order({"mm-1", "M", Side::kBuy, 4000, 0}), std::invalid_argument);
    EXPECT_TRUE(rig.kalshi.seen().empty());
    EXPECT_TRUE(valid_client_order_id("mm-1796400000-17:a+b=c/d_e"));
}

TEST(KalshiRest, CancelOrder) {
    RestRig rig;
    rig.kalshi.route("DELETE /trade-api/v2/portfolio/events/orders/ord-1", 200,
                     R"({"order_id": "ord-1", "client_order_id": "mm-1", "reduced_by": "5.00"})");
    const auto a = rig.client(OrderPermission::kAllowOrders).cancel_order("ord-1", "M-3.48");
    EXPECT_EQ(a.reduced_by, 500);
    const auto seen = rig.kalshi.seen();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].uri, "/trade-api/v2/portfolio/events/orders/ord-1?market_ticker=M-3.48");
    rig.expect_signed(seen[0]);
}

TEST(KalshiRest, PricesGoOutAsFourDecimalDollars) {
    EXPECT_EQ(KalshiRest::order_body({"a", "M", Side::kBuy, 100, 1})["price"], "0.0100");
    EXPECT_EQ(KalshiRest::order_body({"a", "M", Side::kBuy, 9900, 12})["price"], "0.9900");
    EXPECT_EQ(KalshiRest::order_body({"a", "M", Side::kBuy, 9900, 12})["count"], "12.00");
    EXPECT_EQ(KalshiRest::order_body({"a", "M", Side::kBuy, 4000, 1})["side"], "bid");
}

}  // namespace
}  // namespace mm::io
