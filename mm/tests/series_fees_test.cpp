#include "io/series_fees.h"

#include <gtest/gtest.h>

namespace mm::io {
namespace {

using json = nlohmann::json;

// GET /series/KXAAAGASD on 2026-12-05, trimmed.
const char* kGasSeries = R"({"series": {"ticker": "KXAAAGASD", "frequency": "daily",
    "fee_type": "quadratic", "fee_multiplier": 1, "title": "US gas price up"}})";

json with(const std::string& type, const json& mult) {
    json j = json::parse(kGasSeries);
    j["series"]["fee_type"] = type;
    j["series"]["fee_multiplier"] = mult;
    return j;
}

TEST(SeriesFees, KXAAAGASD) {
    const SeriesFees f = series_fees_from_json(json::parse(kGasSeries));
    EXPECT_EQ(f.series, "KXAAAGASD");
    EXPECT_EQ(f.fee_type, "quadratic");
    EXPECT_EQ(f.multiplier_ppm, 1'000'000);
    EXPECT_EQ(f.schedule.taker_rate_ppm, 70000);
    EXPECT_EQ(f.schedule.maker_rate_ppm, 0) << "quadratic: no maker fee";
    EXPECT_EQ(f.schedule.multiplier_ppm, 1'000'000);
    EXPECT_EQ(describe(f),
              "KXAAAGASD: quadratic x1 (taker 0.07 x mult x C x P x (1-P), no maker fee)");
    EXPECT_EQ(to_json(f)["maker_rate_ppm"], 0);
}

TEST(SeriesFees, MultipliersAreExact) {
    EXPECT_EQ(series_fees_from_json(with("quadratic", 1.5)).multiplier_ppm, 1'500'000);
    EXPECT_EQ(series_fees_from_json(with("quadratic", 0.25)).multiplier_ppm, 250'000);
    EXPECT_EQ(series_fees_from_json(with("quadratic", "2")).multiplier_ppm, 2'000'000);
    EXPECT_EQ(describe(series_fees_from_json(with("quadratic", 0.25))).substr(0, 26),
              "KXAAAGASD: quadratic x0.25");
    EXPECT_THROW(series_fees_from_json(with("quadratic", -1)), FeeError);
    EXPECT_THROW(series_fees_from_json(with("quadratic", 0.1234567)), FeeError);
    EXPECT_THROW(series_fees_from_json(with("quadratic", 0.333333)), FeeError)
        << "0.07 x 0.333333 is not a whole ppm";
}

TEST(SeriesFees, MissingFieldsAreAnErrorNotADefault) {
    json j = json::parse(kGasSeries);
    j["series"].erase("fee_multiplier");
    EXPECT_THROW(series_fees_from_json(j), FeeError);
    j = json::parse(kGasSeries);
    j["series"].erase("fee_type");
    EXPECT_THROW(series_fees_from_json(j), FeeError);
    EXPECT_THROW(series_fees_from_json(json::object()), FeeError);
}

TEST(SeriesFees, OtherFeeTypesAreRefused) {
    for (const char* t : {"quadratic_with_maker_fees", "quadratic_with_combo_maker_fees", "flat",
                          "something_new"}) {
        EXPECT_THROW(series_fees_from_json(with(t, 1)), FeeError) << t;
    }
}

TEST(SeriesFees, FeeChanges) {
    const TimeMs now = 1'000'000, close = 2'000'000;
    const json none_s = json::parse(R"({"series_fee_change_arr": []})");
    const json none_e = json::parse(R"({"cursor": "", "event_fee_changes": []})");
    EXPECT_NO_THROW(check_fee_changes(none_s, none_e, now, close));
    // 1970-01-01T00:25:00Z is 1,500,000 ms: before the close.
    const json soon = json::parse(R"({"series_fee_change_arr": [{"id": "1",
        "series_ticker": "KXAAAGASD", "fee_type": "quadratic", "fee_multiplier": 2,
        "scheduled_ts": "1970-01-01T00:25:00Z"}]})");
    EXPECT_THROW(check_fee_changes(soon, none_e, now, close), FeeError);
    EXPECT_NO_THROW(check_fee_changes(soon, none_e, now, 1'400'000)) << "after the close";
    EXPECT_NO_THROW(check_fee_changes(soon, none_e, 1'600'000, close)) << "already in effect";
    json unreadable = soon;
    unreadable["series_fee_change_arr"][0]["scheduled_ts"] = "soon";
    EXPECT_THROW(check_fee_changes(unreadable, none_e, now, close), FeeError);
    const json override_ = json::parse(
        R"({"event_fee_changes": [{"event_ticker": "E", "fee_type_override": null,
            "fee_multiplier_override": 0.5}]})");
    EXPECT_THROW(check_fee_changes(none_s, override_, now, close), FeeError);
    const json cleared = json::parse(
        R"({"event_fee_changes": [{"event_ticker": "E", "fee_type_override": null,
            "fee_multiplier_override": null}]})");
    EXPECT_NO_THROW(check_fee_changes(none_s, cleared, now, close));
}

}  // namespace
}  // namespace mm::io
