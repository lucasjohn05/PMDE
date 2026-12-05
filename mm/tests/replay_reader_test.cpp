#include "io/replay_reader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#include "core/ladder.h"

namespace mm::io {
namespace {

const std::string kDataDir = MM_TEST_DATA_DIR;

TEST(SessionReader, ParsesARealRecording) {
    std::ifstream f(kDataDir + "/session_26dec05_sample.jsonl");
    ASSERT_TRUE(f);
    SessionReader r(f);
    Ladder ladder;
    int snapshots = 0, deltas = 0;
    TimeMs last_delta_ts = 0;
    while (auto rec = r.next()) {
        EXPECT_EQ(rec->rung.event, "KXAAAGASD-26DEC05");
        EXPECT_EQ(rec->rung.strike_type, "greater");
        EXPECT_EQ(rec->rung.open_ms, 1796389200000);
        ladder.add_rung(rec->rung.market, rec->rung.strike);
        EXPECT_TRUE(ladder.apply(rec->event)) << "line " << r.line();
        if (std::holds_alternative<BookSnapshot>(rec->event)) {
            ++snapshots;
            EXPECT_FALSE(rec->venue_ts);
        } else if (std::holds_alternative<BookDelta>(rec->event)) {
            ++deltas;
            EXPECT_TRUE(rec->venue_ts);
            last_delta_ts = ts_of(rec->event);
        }
    }
    EXPECT_EQ(snapshots, 17);
    EXPECT_EQ(deltas, 62 - 17);
    EXPECT_EQ(ladder.size(), 17u);
    EXPECT_EQ(ladder.rungs().front().strike, 34550);
    EXPECT_EQ(ladder.rungs().back().strike, 35350);
    EXPECT_EQ(last_delta_ts, 1796439363076);
    for (const Rung& rung : ladder.rungs()) {
        EXPECT_TRUE(rung.book.trusted()) << rung.market;
    }
    // The last line in the file: a 10-contract YES bid at 19c came back on
    // the 3.4750 rung, behind a 99c best bid.
    const auto i = ladder.index_of("KXAAAGASD-26DEC05-3.4750");
    ASSERT_TRUE(i);
    EXPECT_EQ(ladder.rungs()[*i].book.best_bid()->price, 9900);
}

TEST(SessionReader, StaleLinesAndClockSkew) {
    std::istringstream in(
        R"({"market":"M","series":"S","event":"E","strike_type":"greater","floor":"3.48","open_ms":1,"type":"delta","seq":5,"ts_ms":10000,"recv_ms":12500,"side":"yes","price":4100,"delta":100})"
        "\n\n"
        R"({"market":"M","series":"S","event":"E","strike_type":"greater","floor":"3.48","open_ms":1,"type":"stale","recv_ms":13000,"stale":"seq_gap"})"
        "\n"
        R"({"market":"M","series":"S","event":"E","strike_type":"greater","floor":"3.48","open_ms":1,"type":"delta","seq":7,"ts_ms":14000,"recv_ms":14100,"side":"no","price":5000,"delta":-1,"stale":"invalid_update"})"
        "\n"
        R"({"market":"M","series":"S","event":"E","strike_type":"greater","floor":"3.48","open_ms":1,"type":"snapshot","seq":1,"recv_ms":15000})"
        "\n");
    SessionReader r(in);
    auto a = r.next();
    ASSERT_TRUE(a);
    EXPECT_EQ(a->rung.strike, 34800);
    auto b = r.next();
    ASSERT_TRUE(b);
    ASSERT_TRUE(std::holds_alternative<BookStale>(b->event));
    EXPECT_EQ(std::get<BookStale>(b->event).reason, "seq_gap");
    // No ts_ms: recv_ms moved by the last skew (10000 - 12500).
    EXPECT_EQ(ts_of(b->event), 13000 - 2500);
    auto c = r.next();
    ASSERT_TRUE(c);
    EXPECT_TRUE(std::holds_alternative<BookStale>(c->event))
        << "a delta PMDE marked stale is a stale event, not a delta";
    auto d = r.next();
    ASSERT_TRUE(d);
    EXPECT_TRUE(std::holds_alternative<BookSnapshot>(d->event));
    EXPECT_EQ(ts_of(d->event), 15000 - 100);
    EXPECT_FALSE(r.next());
}

TEST(SessionReader, MalformedLinesNameTheLine) {
    std::istringstream in(
        R"({"market":"M","open_ms":1,"recv_ms":2,"type":"snapshot"})"
        "\n"
        R"({"market":"M","open_ms":1,"recv_ms":2,"type":"delta","side":"maybe","price":1,"delta":1})"
        "\n");
    SessionReader r(in);
    EXPECT_TRUE(r.next());
    try {
        r.next();
        FAIL() << "no error";
    } catch (const ParseError& e) {
        EXPECT_NE(std::string(e.what()).find("line 2"), std::string::npos) << e.what();
    }
    EXPECT_THROW(parse_session_line("not json", 0), ParseError);
    EXPECT_THROW(
        parse_session_line(
            R"({"market":"M","open_ms":1,"recv_ms":2,"type":"delta","side":"yes","price":20000,"delta":1})",
            0),
        ParseError);
}

TEST(Trades, ParsesRealTradesAndSortsThem) {
    std::ifstream f(kDataDir + "/trades_26dec05_sample.jsonl");
    ASSERT_TRUE(f);
    auto trades = read_trades(f);
    ASSERT_EQ(trades.size(), 20u);
    EXPECT_TRUE(std::is_sorted(trades.begin(), trades.end(),
                               [](const Trade& a, const Trade& b) { return a.ts < b.ts; }));
    // The newest one: 50 contracts, taker bought YES at 24c.
    const Trade& t = trades.back();
    EXPECT_EQ(t.market, "KXAAAGASD-26DEC05-3.4800");
    EXPECT_EQ(t.ts, 1796440529827);
    EXPECT_EQ(t.yes_price, 2400);
    EXPECT_EQ(t.count, 5000);
    EXPECT_EQ(t.taker, TakerSide::kBuyYes);
}

TEST(ReplaySource, TradesGoBeforeTheFirstLaterBookEvent) {
    std::istringstream in(
        R"({"market":"M","floor":"3.48","strike_type":"greater","open_ms":1,"type":"snapshot","recv_ms":100})"
        "\n"
        R"({"market":"M","floor":"3.48","strike_type":"greater","open_ms":1,"type":"delta","ts_ms":300,"recv_ms":300,"side":"yes","price":4100,"delta":100})"
        "\n"
        R"({"market":"M","floor":"3.48","strike_type":"greater","open_ms":1,"type":"delta","ts_ms":250,"recv_ms":350,"side":"yes","price":4100,"delta":100})"
        "\n");
    SessionReader reader(in);
    std::vector<Trade> trades{{"M", 50, 4100, 100, TakerSide::kSellYes},
                              {"M", 200, 4100, 100, TakerSide::kSellYes},
                              {"M", 300, 4100, 100, TakerSide::kSellYes},
                              {"M", 900, 4100, 100, TakerSide::kSellYes}};
    ReplaySource src(reader, trades);
    std::vector<std::string> order;
    while (auto item = src.next()) {
        const bool trade = std::holds_alternative<Trade>(item->event);
        order.push_back((trade ? "T" : "B") + std::to_string(ts_of(item->event)));
        EXPECT_EQ(item->rung.has_value(), !trade);
    }
    // Book events keep file order even when a time runs backwards (300
    // then 250). A trade at the same time as a book event comes after it,
    // and T300 also waits behind B250, which is not later than it.
    EXPECT_EQ(order,
              (std::vector<std::string>{"T50", "B100", "T200", "B300", "B250", "T300", "T900"}));
}

}  // namespace
}  // namespace mm::io
