#include "log/event_log.h"

#include <type_traits>

namespace mm::log {
namespace {

using nlohmann::json;

json opt(const std::optional<Price>& p) { return p ? json(*p) : json(nullptr); }

json order_json(const PlaceOrder& o) {
    return {{"client_id", o.client_id},
            {"market", o.market},
            {"side", to_string(o.side)},
            {"price", o.price},
            {"size", o.size}};
}

}  // namespace

json to_json(const LogRecord& rec) {
    return std::visit(
        [](const auto& r) -> json {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, FairLog>) {
                json rungs = json::array();
                for (std::size_t i = 0; i < r.fairs.size(); ++i) {
                    rungs.push_back(
                        {{"market", r.markets[i]},
                         {"strike_e4", r.fairs[i].strike},
                         {"quoted", r.fairs[i].quotable()},
                         {"why", r.fairs[i].quotable() ? json(nullptr)
                                                       : json(to_string(r.fairs[i].why))}});
                    if (r.fairs[i].why != NoFair::kNoForecast) {
                        rungs.back().update({{"c", r.fairs[i].c},
                                             {"p_raw", r.fairs[i].p_raw},
                                             {"p_above", r.fairs[i].p_above},
                                             {"fair", r.fairs[i].fair},
                                             {"moved", r.fairs[i].moved},
                                             {"calibration_error", r.fairs[i].calibration_error},
                                             {"half_spread", r.half_spreads[i]}});
                    }
                }
                return {{"t", r.ts}, {"kind", "fair"}, {"event", r.event}, {"rungs", rungs}};
            } else if constexpr (std::is_same_v<T, TopLog>) {
                return {{"t", r.ts},
                        {"kind", "top"},
                        {"market", r.market},
                        {"bid", opt(r.bid)},
                        {"ask", opt(r.ask)},
                        {"bid_size_centi", r.bid_size},
                        {"ask_size_centi", r.ask_size},
                        {"trusted", r.trusted}};
            } else if constexpr (std::is_same_v<T, QuoteLog>) {
                return {{"t", r.ts},
                        {"kind", "quote"},
                        {"market", r.market},
                        {"bid", opt(r.target.bid)},
                        {"ask", opt(r.target.ask)},
                        {"size", r.target.size},
                        {"fair", r.target.fair},
                        {"half_spread", r.target.half_spread},
                        {"skew", r.target.skew},
                        {"fair_mode", to_string(r.inputs.mode)},
                        {"w", r.inputs.weight},
                        {"model_fair", r.inputs.model},
                        {"market_mid", opt(r.inputs.mid)}};
            } else if constexpr (std::is_same_v<T, PlaceLog>) {
                json j = order_json(r.order);
                j["t"] = r.ts;
                j["kind"] = "place";
                return j;
            } else if constexpr (std::is_same_v<T, CancelLog>) {
                return {{"t", r.ts},
                        {"kind", "cancel"},
                        {"client_id", r.cancel.client_id},
                        {"market", r.cancel.market}};
            } else if constexpr (std::is_same_v<T, ExecLog>) {
                const ExecReport& e = r.report;
                json j = {{"t", e.ts},
                          {"kind", to_string(e.kind)},
                          {"client_id", e.client_id},
                          {"market", e.market}};
                if (e.kind == ExecKind::kFill) {
                    j["side"] = to_string(e.side);
                    j["price"] = e.price;
                    j["size_centi"] = e.size_centi;
                    j["maker"] = e.maker;
                    j["fee_e4"] = e.fee;
                    j["position_after_centi"] = r.position_after_centi;
                }
                if (!e.reason.empty()) {
                    j["reason"] = e.reason;
                }
                return j;
            } else if constexpr (std::is_same_v<T, RiskRejectLog>) {
                json j = order_json(r.order);
                j.erase("client_id");
                j["t"] = r.ts;
                j["kind"] = "risk_reject";
                j["reason"] = to_string(r.reason);
                return j;
            } else if constexpr (std::is_same_v<T, SkipLog>) {
                auto opt = [](const std::optional<Price>& p) {
                    return p ? nlohmann::json(*p) : nlohmann::json(nullptr);
                };
                return {{"t", r.ts},
                        {"kind", r.skipping ? "skip" : "skip_end"},
                        {"market", r.market},
                        {"strike_e4", r.strike},
                        {"fair", r.fair},
                        {"mid", opt(r.book.mid)},
                        {"bid", opt(r.book.bid)},
                        {"ask", opt(r.book.ask)},
                        {"gap", r.book.gap},
                        {"threshold", r.threshold}};
            } else if constexpr (std::is_same_v<T, HaltLog>) {
                return {{"t", r.ts}, {"kind", r.halted ? "halt" : "resume"}, {"reason", r.reason}};
            } else if constexpr (std::is_same_v<T, KillLog>) {
                return {{"t", r.ts}, {"kind", "kill"}, {"reason", r.reason}};
            } else if constexpr (std::is_same_v<T, SettleLog>) {
                return {{"t", r.ts},
                        {"kind", "settle"},
                        {"market", r.market},
                        {"result", r.yes ? "yes" : "no"},
                        {"position_centi", r.position_centi}};
            } else {
                static_assert(std::is_same_v<T, ViolationLog>);
                const ViolationEpisode& e = r.episode;
                return {{"t", e.end},
                        {"kind", "violation"},
                        {"easy_market", e.easy_market},
                        {"hard_market", e.hard_market},
                        {"easy_strike_e4", e.easy_strike},
                        {"hard_strike_e4", e.hard_strike},
                        {"start_ms", e.start},
                        {"end_ms", e.end},
                        {"duration_ms", e.end - e.start},
                        {"open_at_end", e.open_at_end},
                        {"updates", e.updates},
                        {"first_edge_bps", e.first_edge},
                        {"first_top_size_centi", e.first_top_size},
                        {"max_edge_bps", e.max_edge},
                        {"max_top_size_centi", e.max_top_size},
                        {"max_crossable_size_centi", e.max_crossable_size},
                        {"max_crossable_gross_e4", e.max_crossable_gross},
                        {"max_crossable_net_e4", e.max_crossable_net}};
            }
        },
        rec);
}

}  // namespace mm::log
