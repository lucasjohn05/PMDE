#include "app/alert_feed.h"

#include <cstdio>
#include <set>
#include <stdexcept>

namespace mm::app {

using nlohmann::json;

std::vector<AlertCandidate> parse_post(const json& post) {
    std::vector<AlertCandidate> out;
    if (!post.is_object() || post.value("backlog", false) || post.value("reply", false)) {
        return out;
    }
    const auto alerts = post.find("alerts");
    if (alerts == post.end() || !alerts->is_array() || !post.contains("day_x") ||
        !post.contains("recv_ms")) {
        return out;
    }
    std::set<std::string> seen;
    for (const auto& a : *alerts) {
        const std::string state = a.value("state", "");
        if (state.empty() || !seen.insert(state).second) {
            continue;
        }
        AlertCandidate c;
        c.state = state;
        c.day_x = post.at("day_x").get<std::string>();
        c.key = state + "-" + c.day_x;
        c.recv_ms = post.at("recv_ms").get<TimeMs>();
        out.push_back(std::move(c));
    }
    return out;
}

namespace {

// Days since 1970-01-01 of a proleptic Gregorian date, and back (Howard
// Hinnant's algorithms).
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

void civil_from_days(std::int64_t z, std::int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

// The day (since the epoch) of the n-th Sunday of a month.
std::int64_t nth_sunday(std::int64_t y, unsigned m, int n) {
    const std::int64_t first = days_from_civil(y, m, 1);
    const std::int64_t wd = (first + 4) % 7;  // 1970-01-01 was a Thursday; 0 = Sunday
    return first + (7 - wd) % 7 + 7 * (n - 1);
}

std::string iso(std::int64_t days) {
    std::int64_t y;
    unsigned m, d;
    civil_from_days(days, y, m, d);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u", static_cast<long long>(y), m, d);
    return buf;
}

std::int64_t parse_day(const std::string& day) {
    int y = 0;
    unsigned m = 0, d = 0;
    if (day.size() != 10 || std::sscanf(day.c_str(), "%4d-%2u-%2u", &y, &m, &d) != 3 || m < 1 ||
        m > 12 || d < 1 || d > 31) {
        throw std::invalid_argument("bad day \"" + day + "\"");
    }
    return days_from_civil(y, m, d);
}

}  // namespace

std::string ny_date(TimeMs utc_ms) {
    constexpr TimeMs kDay = 86'400'000, kHour = 3'600'000;
    const std::int64_t utc_day = (utc_ms >= 0 ? utc_ms : utc_ms - kDay + 1) / kDay;
    std::int64_t y;
    unsigned m, d;
    civil_from_days(utc_day, y, m, d);
    // 2:00 EST is 7:00 UTC; 2:00 EDT is 6:00 UTC.
    const TimeMs dst_start = nth_sunday(y, 3, 2) * kDay + 7 * kHour;
    const TimeMs dst_end = nth_sunday(y, 11, 1) * kDay + 6 * kHour;
    const TimeMs offset = utc_ms >= dst_start && utc_ms < dst_end ? -4 * kHour : -5 * kHour;
    const TimeMs local = utc_ms + offset;
    return iso((local >= 0 ? local : local - kDay + 1) / kDay);
}

std::string li_market(const std::string& state, const std::string& day_x) {
    static const char* kMonths[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                    "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
    std::int64_t y;
    unsigned m, d;
    civil_from_days(parse_day(day_x) + 1, y, m, d);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02lld%s%02u", static_cast<long long>(y % 100), kMonths[m - 1],
                  d);
    return "KXAAAGASCD" + state + "-" + buf + "-LI";
}

std::string event_of_market(const std::string& market) {
    const auto i = market.rfind('-');
    return i == std::string::npos ? market : market.substr(0, i);
}

json to_json(const AlertState& s) {
    json alerts = json::object();
    for (const auto& [key, v] : s.alerts) {
        const auto& [a, h] = v;
        alerts[key] = {
            {"market", a.market},   {"day", a.day},           {"recv_ms", a.recv_ms},
            {"open_ms", a.open_ms}, {"close_ms", a.close_ms}, {"filled_centi", h.filled_centi},
            {"cost_e4", h.cost},    {"fees_e4", h.fees},      {"done", h.done}};
    }
    return {{"alerts", alerts}, {"killed_day", s.killed_day}};
}

AlertState alert_state_from_json(const json& j) {
    AlertState s;
    s.killed_day = j.value("killed_day", "");
    const json alerts = j.value("alerts", json::object());  // items() must not outlive it
    for (const auto& [key, v] : alerts.items()) {
        AlertSpec a{key,
                    v.at("market").get<std::string>(),
                    v.at("day").get<std::string>(),
                    v.at("recv_ms").get<TimeMs>(),
                    v.at("open_ms").get<TimeMs>(),
                    v.at("close_ms").get<TimeMs>()};
        AlertHolding h{v.at("filled_centi").get<SizeCenti>(), v.at("cost_e4").get<Money>(),
                       v.at("fees_e4").get<Money>(), v.at("done").get<bool>()};
        s.alerts[key] = {a, h};
    }
    return s;
}

}  // namespace mm::app
