#include "io/config.h"

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>

#include "log/event_log.h"

namespace mm::io {
namespace {

TEST(Config, TheCheckedInConfigLoadsWithTheSmallProfile) {
    std::ifstream f(std::string(MM_SOURCE_DIR) + "/config/ladder-mm.json");
    ASSERT_TRUE(f);
    Config c = load_config(f);
    EXPECT_EQ(c.series, "KXAAAGASD");
    EXPECT_EQ(c.limits_profile, "small");
    const RiskLimits& s = c.strategy.risk;
    EXPECT_EQ(c.strategy.quoter.size, 2);
    EXPECT_EQ(s.max_order_size, 2);
    EXPECT_EQ(s.max_position_per_strike, 5);
    EXPECT_EQ(s.max_net_exposure, 10);
    EXPECT_EQ(s.max_gross_contracts, 20);
    EXPECT_EQ(s.daily_loss_cap, 8 * 10000);
    EXPECT_LE(worst_case_collateral(s, 17), 25 * 10000) << "fits a $25 account";
    c.use_limits("full");
    EXPECT_EQ(c.strategy.quoter.size, 5);
    EXPECT_EQ(c.strategy.risk.max_position_per_strike, 25);
    EXPECT_EQ(c.strategy.risk.max_net_exposure, 50);
    EXPECT_FALSE(c.strategy.risk.max_gross_contracts);
    EXPECT_EQ(c.strategy.risk.daily_loss_cap, 25 * 10000);
    EXPECT_EQ(limits_json(c)["profile"], "full");
    EXPECT_THROW(c.use_limits("huge"), std::invalid_argument);
}

TEST(Config, ProfilesSpellOutEveryLimit) {
    const std::string p = R"("quote_size":2,"max_order_size":2,"max_position_per_strike":5,)"
                          R"("max_net_exposure":10,"daily_loss_cap_dollars":8)";
    std::istringstream ok(R"({"risk":{"profile":"a","profiles":{"a":{)" + p + "}}}}");
    EXPECT_EQ(load_config(ok).strategy.risk.max_net_exposure, 10);
    std::istringstream missing(
        R"({"risk":{"profile":"a","profiles":{"a":{"quote_size":2,"max_order_size":2}}}})");
    EXPECT_THROW(load_config(missing), std::invalid_argument);
    std::istringstream unknown_active(R"({"risk":{"profile":"b","profiles":{"a":{)" + p + "}}}}");
    EXPECT_THROW(load_config(unknown_active), std::invalid_argument);
    std::istringstream too_big(
        R"({"risk":{"profile":"a","profiles":{"a":{"quote_size":3,"max_order_size":2,)"
        R"("max_position_per_strike":5,"max_net_exposure":10,"daily_loss_cap_dollars":8}}}})");
    EXPECT_THROW(load_config(too_big), std::invalid_argument) << "quotes the risk check refuses";
    std::istringstream flat(R"({"risk":{"max_order_size":5}})");
    EXPECT_THROW(load_config(flat), std::invalid_argument) << "limits only come in a profile";
}

TEST(Config, OverridesAndRejectsUnknownKeys) {
    std::istringstream in(R"({"quoter":{"base_half_spread":300,"uncertainty_mult":0.5},)"
                          R"("fill_sim":{"queue":"through_only","latency_ms":100}})");
    const Config c = load_config(in);
    EXPECT_EQ(c.strategy.quoter.base_half_spread, 300);
    EXPECT_DOUBLE_EQ(c.strategy.quoter.uncertainty_mult, 0.5);
    EXPECT_EQ(c.fill_sim.queue, QueueModel::kThroughOnly);
    EXPECT_EQ(c.fill_sim.latency_ms, 100);
    std::istringstream typo(R"({"risk":{"max_positon_per_strike":5}})");
    EXPECT_THROW(load_config(typo), std::invalid_argument);
    std::istringstream range(R"({"quoter":{"base_half_spread":0}})");
    EXPECT_THROW(load_config(range), std::invalid_argument);
}

TEST(Config, FeesAreNotConfigurable) {
    std::istringstream in(R"({"fees":{"maker_rate_ppm":0}})");
    try {
        load_config(in);
        FAIL() << "a fees block was accepted";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("series API"), std::string::npos);
    }
}

TEST(Config, QueueModelNames) {
    EXPECT_EQ(parse_queue_model("through_only"), QueueModel::kThroughOnly);
    EXPECT_STREQ(to_string(parse_queue_model("front_of_queue")), "front_of_queue");
    EXPECT_THROW(parse_queue_model("back_of_queue"), std::invalid_argument);
}

TEST(Params, LoadsAndValidates) {
    std::istringstream in(
        R"({"event":"KXAAAGASD-26DEC05","as_of":"2026-12-04T12:30:00Z","mean":3.4812,"sigma":0.0031,"df":5,"mean_se":0.0012})");
    const ModelParams p = load_params(in);
    EXPECT_EQ(p.event, "KXAAAGASD-26DEC05");
    EXPECT_DOUBLE_EQ(p.mean, 3.4812);
    EXPECT_EQ(p.df, 5.0);
    std::istringstream bad_time(R"({"event":"E","as_of":"x","mean":3.48,"sigma":0.003})");
    EXPECT_THROW(load_params(bad_time), std::invalid_argument);
    std::istringstream no_sigma(R"({"event":"E","as_of":"2026-12-04T12:30:00Z","mean":3.48})");
    EXPECT_THROW(load_params(no_sigma), std::invalid_argument);
    std::istringstream bad(R"({"event":"E","as_of":"2026-12-04T12:30:00Z","mean":3.48,"sigma":0})");
    EXPECT_THROW(load_params(bad), std::invalid_argument);
}

TEST(EventLog, EveryRecordHasTimeAndKind) {
    std::vector<LogRecord> recs{
        KillLog{5, "x"},
        PlaceLog{6, PlaceOrder{"id", "M", Side::kSell, 4100, 3}},
        RiskRejectLog{7, PlaceOrder{"", "M", Side::kBuy, 4000, 3}, RiskReject::kNetExposure},
    };
    ExecReport f = exec_report(ExecKind::kFill, "id", "M", 8);
    f.size_centi = 300;
    recs.push_back(ExecLog{f, 300});
    for (const auto& r : recs) {
        const auto j = mm::log::to_json(r);
        EXPECT_TRUE(j.contains("t"));
        EXPECT_TRUE(j.contains("kind"));
    }
    EXPECT_EQ(mm::log::to_json(recs[1])["side"], "sell");
    EXPECT_EQ(mm::log::to_json(recs[2])["reason"], "net_exposure");
    EXPECT_EQ(mm::log::to_json(recs[3])["position_after_centi"], 300);
}

}  // namespace
}  // namespace mm::io
