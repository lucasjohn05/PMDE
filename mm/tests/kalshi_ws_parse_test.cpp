#include "io/kalshi_ws_parse.h"

#include <gtest/gtest.h>

namespace mm::io {
namespace {

TEST(WsParse, Snapshot) {
    // Shape from docs.kalshi.com and PMDE's live parser; the NO side is
    // missing because it is empty.
    const auto m = parse_ws_message(
        R"({"type":"orderbook_snapshot","sid":2,"seq":1,"msg":{"market_ticker":"M",
            "yes_dollars_fp":[["0.4300","747.10"],["0.4400","0.00"]]}})",
        99);
    EXPECT_EQ(m.sid, 2);
    EXPECT_EQ(m.seq, 1);
    const auto& s = std::get<BookSnapshot>(m.body);
    EXPECT_EQ(s.market, "M");
    EXPECT_EQ(s.ts, 99) << "no time in the message: receipt";
    ASSERT_EQ(s.yes.size(), 1u) << "zero-size levels are dropped";
    EXPECT_EQ(s.yes[0].price, 4300);
    EXPECT_EQ(s.yes[0].size, 74710);
    EXPECT_TRUE(s.no.empty());
}

TEST(WsParse, Delta) {
    const auto m = parse_ws_message(
        R"({"type":"orderbook_delta","sid":2,"seq":5,"msg":{"market_ticker":"M",
            "price_dollars":"0.9600","delta_fp":"-54.00","side":"no","ts_ms":1669149841000}})",
        1);
    const auto& d = std::get<BookDelta>(m.body);
    EXPECT_EQ(d.side, BookSide::kNo);
    EXPECT_EQ(d.price, 9600);
    EXPECT_EQ(d.delta, -5400);
    EXPECT_EQ(d.ts, 1669149841000);
}

TEST(WsParse, Trade) {
    const auto m = parse_ws_message(
        R"({"type":"trade","sid":3,"seq":9,"msg":{"trade_id":"t","market_ticker":"M",
            "yes_price_dollars":"0.3600","no_price_dollars":"0.6400","count_fp":"136.00",
            "taker_side":"no","taker_outcome_side":"no","taker_book_side":"ask",
            "ts":1669149841,"ts_ms":1669149841000}})",
        1);
    const auto& t = std::get<Trade>(m.body);
    EXPECT_EQ(t.yes_price, 3600);
    EXPECT_EQ(t.count, 13600);
    EXPECT_EQ(t.taker, TakerSide::kSellYes) << "taker_book_side ask: the taker sold YES";
    EXPECT_EQ(t.ts, 1669149841000);
}

TEST(WsParse, Fill) {
    const auto m = parse_ws_message(
        R"({"type":"fill","sid":4,"msg":{"trade_id":"tr","order_id":"o","client_order_id":"mm1-3",
            "market_ticker":"M","is_taker":false,"side":"yes","action":"buy",
            "yes_price_dollars":"0.7500","count_fp":"0.37","fee_cost":"0.012345",
            "purchased_side":"yes","outcome_side":"yes","book_side":"bid","ts_ms":5}})",
        1);
    const auto& f = std::get<WsFill>(m.body);
    EXPECT_EQ(f.client_order_id, "mm1-3");
    EXPECT_EQ(f.side, Side::kBuy);
    EXPECT_EQ(f.yes_price, 7500);
    EXPECT_EQ(f.count, 37);
    EXPECT_EQ(f.fee, 124) << "$0.012345 rounds up to $0.0124";
    EXPECT_FALSE(f.is_taker);
    EXPECT_EQ(f.ts, 5);
}

TEST(WsParse, FillSideFromOutcomeWhenBookSideIsMissing) {
    const auto m = parse_ws_message(
        R"({"type":"fill","msg":{"trade_id":"tr","order_id":"o","market_ticker":"M",
            "yes_price_dollars":"0.7500","count_fp":"1.00","fee_cost":"0","outcome_side":"no"}})",
        1);
    EXPECT_EQ(std::get<WsFill>(m.body).side, Side::kSell);
    EXPECT_THROW(parse_ws_message(
                     R"({"type":"fill","msg":{"trade_id":"tr","order_id":"o","market_ticker":"M",
                         "yes_price_dollars":"0.75","count_fp":"1","fee_cost":"0"}})",
                     1),
                 WsParseError);
}

TEST(WsParse, UserOrderSubscribedAndError) {
    auto m = parse_ws_message(
        R"({"type":"user_order","sid":5,"msg":{"order_id":"o","client_order_id":"c","ticker":"M",
            "status":"canceled","remaining_count_fp":"0.00"}})",
        7);
    const auto& u = std::get<WsUserOrder>(m.body);
    EXPECT_EQ(u.market, "M");
    EXPECT_EQ(u.status, "canceled");
    m = parse_ws_message(R"({"id":1,"type":"subscribed","msg":{"channel":"fill","sid":4}})", 1);
    EXPECT_EQ(m.channel, "fill");
    EXPECT_EQ(m.sid, 4);
    m = parse_ws_message(R"({"id":1,"type":"error","msg":{"code":2,"msg":"Params required"}})", 1);
    EXPECT_NE(m.error.find("Params required"), std::string::npos);
    m = parse_ws_message(R"({"type":"something_new","msg":{}})", 1);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(m.body));
}

TEST(WsParse, Malformed) {
    EXPECT_THROW(parse_ws_message("nope", 1), WsParseError);
    EXPECT_THROW(parse_ws_message(R"({"type":"orderbook_delta","seq":1,"msg":{"market_ticker":"M",
                     "price_dollars":"0.5","delta_fp":"1.00","side":"maybe"}})",
                                  1),
                 WsParseError);
    EXPECT_THROW(
        parse_ws_message(R"({"type":"orderbook_snapshot","seq":1,"msg":{"market_ticker":"M",
                     "yes_dollars_fp":[["0.5"]]}})",
                         1),
        WsParseError);
}

TEST(WsParse, FeeDollars) {
    EXPECT_EQ(parse_fee_dollars("0"), 0);
    EXPECT_EQ(parse_fee_dollars("0.010000"), 100);
    EXPECT_EQ(parse_fee_dollars("1.5"), 15000);
    EXPECT_EQ(parse_fee_dollars("0.000001"), 1);
    EXPECT_FALSE(parse_fee_dollars("0.0000001"));
    EXPECT_FALSE(parse_fee_dollars("-0.01"));
    EXPECT_FALSE(parse_fee_dollars(".5"));
}

}  // namespace
}  // namespace mm::io
