#include "io/config.h"

#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

#include "io/rfc3339.h"

namespace mm::io {
namespace {

using nlohmann::json;

void only_keys(const json& j, const std::string& where, const std::set<std::string>& allowed) {
    if (!j.is_object()) {
        throw std::invalid_argument(where + ": must be an object");
    }
    for (const auto& [key, value] : j.items()) {
        if (!allowed.count(key)) {
            throw std::invalid_argument(where + ": unknown key \"" + key + "\"");
        }
    }
}

template <typename T>
void read_int(const json& j, const char* key, T& dst, std::int64_t lo, std::int64_t hi) {
    auto it = j.find(key);
    if (it == j.end()) {
        return;
    }
    if (!it->is_number_integer()) {
        throw std::invalid_argument(std::string(key) + ": must be an integer");
    }
    const auto v = it->get<std::int64_t>();
    if (v < lo || v > hi) {
        throw std::invalid_argument(std::string(key) + ": out of range");
    }
    dst = static_cast<T>(v);
}

void read_double(const json& j, const char* key, double& dst, double lo, double hi) {
    auto it = j.find(key);
    if (it == j.end()) {
        return;
    }
    if (!it->is_number()) {
        throw std::invalid_argument(std::string(key) + ": must be a number");
    }
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < lo || v > hi) {
        throw std::invalid_argument(std::string(key) + ": out of range");
    }
    dst = v;
}

}  // namespace

Config load_config(std::istream& in) {
    const json j = json::parse(in);
    only_keys(j, "config",
              {"series", "quoter", "risk", "fees", "fill_sim", "replace_threshold",
               "stop_before_close_ms", "comment"});
    Config c;
    c.series = j.value("series", c.series);
    StrategyConfig& s = c.strategy;
    read_int(j, "replace_threshold", s.replace_threshold, kTick, kMaxPrice);
    read_int(j, "stop_before_close_ms", c.stop_before_close_ms, 0, 24 * 3600 * 1000);
    if (auto q = j.find("quoter"); q != j.end()) {
        only_keys(*q, "quoter",
                  {"base_half_spread", "uncertainty_mult", "max_half_spread", "skew_per_contract",
                   "ladder_skew_per_contract", "size", "min_price", "max_price"});
        QuoterConfig& qc = s.quoter;
        read_int(*q, "base_half_spread", qc.base_half_spread, 1, kMaxPrice);
        read_double(*q, "uncertainty_mult", qc.uncertainty_mult, 0, 100);
        read_int(*q, "max_half_spread", qc.max_half_spread, 1, kMaxPrice);
        read_int(*q, "skew_per_contract", qc.skew_per_contract, 0, kMaxPrice);
        read_int(*q, "ladder_skew_per_contract", qc.ladder_skew_per_contract, 0, kMaxPrice);
        read_int(*q, "size", qc.size, 1, 1000);
        read_int(*q, "min_price", qc.min_price, kTick, kMaxPrice - kTick);
        read_int(*q, "max_price", qc.max_price, kTick, kMaxPrice - kTick);
    }
    if (auto r = j.find("risk"); r != j.end()) {
        only_keys(*r, "risk",
                  {"max_order_size", "max_position_per_strike", "max_net_exposure",
                   "daily_loss_cap_dollars", "min_price", "max_price"});
        RiskLimits& rl = s.risk;
        read_int(*r, "max_order_size", rl.max_order_size, 1, 1000);
        read_int(*r, "max_position_per_strike", rl.max_position_per_strike, 0, 100000);
        read_int(*r, "max_net_exposure", rl.max_net_exposure, 0, 100000);
        std::int64_t cap_dollars = rl.daily_loss_cap / 10000;
        read_int(*r, "daily_loss_cap_dollars", cap_dollars, 0, 1000000);
        rl.daily_loss_cap = cap_dollars * 10000;
        read_int(*r, "min_price", rl.min_price, kTick, kMaxPrice - kTick);
        read_int(*r, "max_price", rl.max_price, kTick, kMaxPrice - kTick);
    }
    if (auto f = j.find("fees"); f != j.end()) {
        only_keys(*f, "fees", {"taker_rate_ppm", "maker_rate_ppm", "multiplier_ppm"});
        read_int(*f, "taker_rate_ppm", s.fees.taker_rate_ppm, 0, 1000000);
        read_int(*f, "maker_rate_ppm", s.fees.maker_rate_ppm, 0, 1000000);
        read_int(*f, "multiplier_ppm", s.fees.multiplier_ppm, 0, 1000000);
    }
    if (auto f = j.find("fill_sim"); f != j.end()) {
        only_keys(*f, "fill_sim", {"latency_ms", "queue"});
        read_int(*f, "latency_ms", c.fill_sim.latency_ms, 0, 60000);
        c.fill_sim.queue = parse_queue_model(f->value("queue", "front_of_queue"));
    }
    return c;
}

QueueModel parse_queue_model(const std::string& name) {
    if (name == "front_of_queue") {
        return QueueModel::kFrontOfQueue;
    }
    if (name == "through_only") {
        return QueueModel::kThroughOnly;
    }
    throw std::invalid_argument("queue model \"" + name +
                                "\": must be front_of_queue or through_only");
}

const char* to_string(QueueModel q) {
    return q == QueueModel::kFrontOfQueue ? "front_of_queue" : "through_only";
}

ModelParams load_params(std::istream& in) {
    const json j = json::parse(in);
    only_keys(j, "params", {"event", "as_of", "mean", "sigma", "df", "mean_se", "source"});
    ModelParams p;
    if (!j.contains("event") || !j["event"].is_string() || !j.contains("mean") ||
        !j.contains("sigma") || !j.contains("as_of")) {
        throw std::invalid_argument("params: event, as_of, mean and sigma are required");
    }
    p.event = j["event"].get<std::string>();
    p.mean = std::numeric_limits<double>::quiet_NaN();
    read_double(j, "mean", p.mean, 0, 100);
    read_double(j, "sigma", p.sigma, 0, 100);
    if (j.contains("df")) {
        double df = 0;
        read_double(j, "df", df, 1, 1e9);
        p.df = df;
    }
    read_double(j, "mean_se", p.mean_se, 0, 100);
    if (auto err = validate(p)) {
        throw std::invalid_argument("params: " + *err);
    }
    return p;
}

std::vector<MarketInfo> load_markets(std::istream& in) {
    const json j = json::parse(in);
    if (!j.is_array()) {
        throw std::invalid_argument("markets: must be an array");
    }
    std::vector<MarketInfo> out;
    for (const json& m : j) {
        MarketInfo info;
        info.ticker = m.at("ticker").get<std::string>();
        info.result = m.value("result", "");
        if (auto close = parse_rfc3339_ms(m.value("close_time", ""))) {
            info.close_ms = *close;
        }
        out.push_back(std::move(info));
    }
    return out;
}

}  // namespace mm::io
