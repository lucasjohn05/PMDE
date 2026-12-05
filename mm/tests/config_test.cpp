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
    EXPECT_EQ(c.strategy.fair_mode, FairMode::kMidAnchored);
    EXPECT_DOUBLE_EQ(c.strategy.mid_weight, 0.0) << "decisions D46";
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
    std::istringstream in(R"({"quoter":{"min_half_spread":300,"calibration_error_mult":0.5},)"
                          R"("fill_sim":{"queue":"through_only","latency_ms":100}})");
    const Config c = load_config(in);
    EXPECT_EQ(c.strategy.quoter.min_half_spread, 300);
    EXPECT_DOUBLE_EQ(c.strategy.quoter.calibration_error_mult, 0.5);
    EXPECT_EQ(c.fill_sim.queue, QueueModel::kThroughOnly);
    EXPECT_EQ(c.fill_sim.latency_ms, 100);
    std::istringstream typo(R"({"risk":{"max_positon_per_strike":5}})");
    EXPECT_THROW(load_config(typo), std::invalid_argument);
    std::istringstream range(R"({"quoter":{"min_half_spread":0}})");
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

// What gas.mm_params writes (pmde/gas), trimmed to two strikes.
const std::string kParams = R"({
  "event": "KXAAAGASD-26DEC02", "as_of": "2026-12-01T12:03:45Z",
  "source": "gas: paper trader national prediction", "p_prev": 3.4889,
  "fitted_range": {"lo_c": -2.5, "hi_c": 6.0},
  "strikes": [{"strike": 3.46, "c": -2.89, "p_above": 0.93733},
              {"strike": 3.465, "c": -2.39, "p_above": 0.74465}],
  "calibration_error": [{"c": -3.0, "mae": 0.0013}, {"c": -2.5, "mae": 0.0048}],
  "inputs": {"day_file": "2026-12-02.json"}})";

ModelParams params_from(const std::string& text) {
    std::istringstream in(text);
    return load_params(in);
}

// kParams with one piece of text replaced.
std::string with(const std::string& from, const std::string& to) {
    std::string text = kParams;
    const auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    return text.replace(at, from.size(), to);
}

TEST(Params, LoadsTheGasModelsFile) {
    const ModelParams p = params_from(kParams);
    EXPECT_EQ(p.event, "KXAAAGASD-26DEC02");
    EXPECT_EQ(p.as_of, 1'796'126'625'000);  // 2026-12-01T12:03:45Z
    EXPECT_EQ(p.source, "gas: paper trader national prediction");
    ASSERT_EQ(p.strikes.size(), 2u);
    EXPECT_EQ(p.strikes[1].strike, 34650);
    EXPECT_DOUBLE_EQ(p.strikes[1].c, -2.39);
    EXPECT_DOUBLE_EQ(p.strikes[1].p_above, 0.74465);
    EXPECT_DOUBLE_EQ(p.fitted_lo_c, -2.5);
    EXPECT_DOUBLE_EQ(p.fitted_hi_c, 6.0);
    ASSERT_EQ(p.calibration_error.size(), 2u);
    EXPECT_DOUBLE_EQ(p.calibration_error[1].mae, 0.0048);
    EXPECT_EQ(params_json(p, std::nullopt)["strikes"], 2);
}

TEST(Params, RefusesAnIncompleteOrMalformedFile) {
    EXPECT_THROW(params_from(with("2026-12-01T12:03:45Z", "x")), std::invalid_argument);
    EXPECT_THROW(params_from(with(R"("fitted_range")", R"("range")")), std::invalid_argument)
        << "the range is required, so it is never assumed";
    EXPECT_THROW(params_from(with(R"("hi_c": 6.0)", R"("hi_c": -3.0)")), std::invalid_argument);
    EXPECT_THROW(params_from(with(R"("p_above": 0.74465)", R"("p_above": 1.2)")),
                 std::invalid_argument);
    EXPECT_THROW(params_from(with(R"("strike": 3.465)", R"("strike": 3.455)")),
                 std::invalid_argument)
        << "strikes out of order";
    EXPECT_THROW(params_from(with(R"("calibration_error")", R"("errors")")), std::invalid_argument);
    EXPECT_THROW(params_from(with(R"("p_prev")", R"("mean")")), std::invalid_argument)
        << "the old parametric file is refused, not half-read";
}

TEST(Config, FairMode) {
    std::istringstream none("{}");
    const Config d = load_config(none);
    EXPECT_EQ(d.strategy.fair_mode, FairMode::kMidAnchored) << "the default";
    EXPECT_DOUBLE_EQ(d.strategy.mid_weight, 0.0) << "decisions D46";
    std::istringstream model(R"({"fair":{"mode":"model"}})");
    EXPECT_EQ(load_config(model).strategy.fair_mode, FairMode::kModel);
    std::istringstream w(R"({"fair":{"mode":"mid_anchored","mid_weight":0.35}})");
    const Config c = load_config(w);
    EXPECT_DOUBLE_EQ(c.strategy.mid_weight, 0.35);
    EXPECT_EQ(fair_json(c.strategy)["mode"], "mid_anchored");
    EXPECT_EQ(fair_json(c.strategy)["book_has_own_orders"], false);
    std::istringstream bad(R"({"fair":{"mode":"mid"}})");
    EXPECT_THROW(load_config(bad), std::invalid_argument);
    std::istringstream range(R"({"fair":{"mid_weight":1.5}})");
    EXPECT_THROW(load_config(range), std::invalid_argument);
    std::istringstream typo(R"({"fair":{"weight":0.3}})");
    EXPECT_THROW(load_config(typo), std::invalid_argument);
}

TEST(EventLog, QuoteRecordsCarryTheFairInputs) {
    QuoteLog q{9, "M", TargetQuote{}, FairInputs{FairMode::kMidAnchored, 0.2, 7200, 6400}};
    q.target.fair = 6560;
    const auto j = mm::log::to_json(q);
    EXPECT_EQ(j["fair_mode"], "mid_anchored");
    EXPECT_DOUBLE_EQ(j["w"].get<double>(), 0.2);
    EXPECT_EQ(j["model_fair"], 7200);
    EXPECT_EQ(j["market_mid"], 6400);
    EXPECT_EQ(j["fair"], 6560);
    q.inputs.mid.reset();
    EXPECT_TRUE(mm::log::to_json(q)["market_mid"].is_null());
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
