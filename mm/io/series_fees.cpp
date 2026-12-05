#include "io/series_fees.h"

#include "io/rfc3339.h"

namespace mm::io {

using json = nlohmann::json;

namespace {

// "1", "1.5", "0.25": a decimal with up to six places, as ppm. JSON
// numbers are read through their shortest round-trip text (as strikes
// are, decisions D29), so 1.5 is exactly 1500000.
std::optional<std::int64_t> decimal_ppm(const std::string& s) {
    const std::size_t dot = s.find('.');
    const std::string whole = s.substr(0, dot);
    const std::string frac = dot == std::string::npos ? "" : s.substr(dot + 1);
    if (whole.empty() || whole.size() > 6 || frac.size() > 6) {
        return std::nullopt;
    }
    for (char c : whole + frac) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    std::int64_t ppm = std::stoll(whole) * 1'000'000;
    std::int64_t scale = 100'000;
    for (char c : frac) {
        ppm += (c - '0') * scale;
        scale /= 10;
    }
    return ppm;
}

std::string ppm_text(std::int64_t ppm) {
    std::string s = std::to_string(ppm / 1'000'000);
    if (std::int64_t frac = ppm % 1'000'000) {
        std::string f = std::to_string(frac);
        f.insert(0, 6 - f.size(), '0');
        while (f.back() == '0') {
            f.pop_back();
        }
        s += "." + f;
    }
    return s;
}

}  // namespace

SeriesFees series_fees_from_json(const json& response) {
    const auto s = response.find("series");
    if (s == response.end() || !s->is_object()) {
        throw FeeError("Kalshi's series response has no \"series\" object");
    }
    SeriesFees out;
    out.series = s->value("ticker", "");
    const auto type = s->find("fee_type");
    const auto mult = s->find("fee_multiplier");
    if (type == s->end() || !type->is_string() || mult == s->end() ||
        !(mult->is_number() || mult->is_string())) {
        throw FeeError("Kalshi's series " + out.series +
                       " does not give fee_type and fee_multiplier: refusing to guess the fees");
    }
    out.fee_type = type->get<std::string>();
    const std::string mult_text = mult->is_string() ? mult->get<std::string>() : mult->dump();
    const auto ppm = decimal_ppm(mult_text);
    if (!ppm) {
        throw FeeError("series " + out.series + ": unreadable fee_multiplier " + mult_text);
    }
    out.multiplier_ppm = *ppm;
    if (out.fee_type != "quadratic") {
        throw FeeError("series " + out.series + " has fee_type \"" + out.fee_type +
                       "\": only \"quadratic\" (no maker fee) is supported; how its multiplier "
                       "applies to maker fees is not confirmed (open-questions Q2)");
    }
    try {
        out.schedule = quadratic_fees(out.multiplier_ppm);
    } catch (const std::invalid_argument& e) {
        throw FeeError("series " + out.series + ": fee_multiplier " + mult_text + ": " + e.what());
    }
    return out;
}

void check_fee_changes(const json& series_changes, const json& event_changes, TimeMs now,
                       TimeMs close_ms) {
    for (const json& c : series_changes.value("series_fee_change_arr", json::array())) {
        const auto ts = parse_rfc3339_ms(c.value("scheduled_ts", ""));
        const TimeMs at = ts.value_or(now);
        if (at >= now && at <= close_ms) {
            throw FeeError("a fee change on series " + c.value("series_ticker", "?") +
                           " takes effect before the close (" + c.dump() +
                           "): refusing to trade on fees that will change");
        }
    }
    for (const json& c : event_changes.value("event_fee_changes", json::array())) {
        const bool type = c.contains("fee_type_override") && !c["fee_type_override"].is_null();
        const bool mult =
            c.contains("fee_multiplier_override") && !c["fee_multiplier_override"].is_null();
        if (type || mult) {
            throw FeeError("the event has a fee override (" + c.dump() +
                           "): event overrides are not supported");
        }
    }
}

std::string describe(const SeriesFees& f) {
    return f.series + ": " + f.fee_type + " x" + ppm_text(f.multiplier_ppm) + " (taker " +
           ppm_text(f.schedule.taker_rate_ppm) + " x mult x C x P x (1-P), " +
           (f.schedule.maker_rate_ppm == 0 ? std::string("no maker fee")
                                           : "maker " + ppm_text(f.schedule.maker_rate_ppm)) +
           ")";
}

json to_json(const SeriesFees& f) {
    return {{"series", f.series},
            {"fee_type", f.fee_type},
            {"fee_multiplier_ppm", f.multiplier_ppm},
            {"taker_rate_ppm", f.schedule.taker_rate_ppm},
            {"maker_rate_ppm", f.schedule.maker_rate_ppm}};
}

}  // namespace mm::io
