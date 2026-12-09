// mm_replay: runs a PMDE session recording through the same core code the
// live trader uses.
//
// Inconsistency report (Step 4):
//   mm_replay --session KXAAAGASD-26DEC05.jsonl --series KXAAAGASD-26DEC05.series.json
//             [--episodes episodes.jsonl]
//
// Backtest (Step 5): the full strategy against the recorded books, with
// paper fills from the recorded trades (core/fill_sim.h):
//   mm_replay --session KXAAAGASD-26DEC05.jsonl --params params.json \
//             --series KXAAAGASD-26DEC05.series.json \
//             --trades KXAAAGASD-26DEC05.trades.jsonl \
//             [--markets KXAAAGASD-26DEC05.markets.json] [--config ladder-mm.json] \
//             [--queue front_of_queue|through_only] --log events.jsonl
//
// --queue overrides the config's fill_sim.queue, so both bounds on the
// paper fills can be run from one config. --fair-mode (mid_anchored or
// model) and --mid-weight override the config's "fair" the same way. --limits picks a limits
// profile other than the config's.
//
// --markets supplies results (to settle at the end) and close times (to
// stop quoting stop_before_close_ms before the close).
//
// --series is Kalshi's GET /series/{ticker} response, saved by
// analysis/fetch_trades.py: the fees (io/series_fees.h). It is required;
// there is no default fee.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

#include "app/args.h"
#include "core/consistency.h"
#include "core/fill_sim.h"
#include "core/ladder.h"
#include "core/strategy.h"
#include "io/config.h"
#include "io/replay_reader.h"
#include "io/rfc3339.h"
#include "io/series_fees.h"
#include "log/event_log.h"
#include "log/jsonl_writer.h"

namespace {

using namespace mm;

std::string dollars(Money m) {
    char buf[32];
    const Money a = m < 0 ? -m : m;
    std::snprintf(buf, sizeof buf, "%s$%lld.%04lld", m < 0 ? "-" : "",
                  static_cast<long long>(a / 10000), static_cast<long long>(a % 10000));
    return buf;
}

// Hundredths of a contract as "12.34".
std::string contracts(SizeCenti c) {
    char buf[32];
    const SizeCenti a = c < 0 ? -c : c;
    std::snprintf(buf, sizeof buf, "%s%lld.%02lld", c < 0 ? "-" : "",
                  static_cast<long long>(a / 100), static_cast<long long>(a % 100));
    return buf;
}

template <typename T>
T open_and(const std::string& path, T (*load)(std::istream&)) {
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("cannot open " + path);
    }
    return load(f);
}

// The series' fees from --series, logged to stderr.
io::SeriesFees load_fees(const app::Args& args) {
    const std::string path = args.require("series");
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("cannot open " + path);
    }
    io::SeriesFees fees = io::series_fees_from_json(nlohmann::json::parse(f));
    std::cerr << "mm_replay: fees " << io::describe(fees) << "\n";
    return fees;
}

std::vector<Trade> load_trades(const app::Args& args) {
    if (auto path = args.get("trades")) {
        return open_and<std::vector<Trade>>(*path, io::read_trades);
    }
    return {};
}

// Adds a rung the first time its market shows up. Only "greater" rungs
// make a ladder; anything else is reported once and left out.
bool admit_rung(const io::RungMeta& rung, std::set<std::string>& skipped) {
    if (rung.strike_type == "greater") {
        return true;
    }
    if (skipped.insert(rung.market).second) {
        std::cerr << "mm_replay: skipping " << rung.market << " (strike_type \"" << rung.strike_type
                  << "\")\n";
    }
    return false;
}

int run_consistency(const app::Args& args, std::istream& session_file) {
    std::ofstream episodes_file;
    std::optional<log::JsonlWriter> episodes;
    if (auto path = args.get("episodes")) {
        episodes_file.open(*path);
        if (!episodes_file) {
            throw std::runtime_error("cannot write " + *path);
        }
        episodes.emplace(episodes_file);
    }
    io::SessionReader reader(session_file);
    io::ReplaySource source(reader, load_trades(args));
    Ladder ladder;
    const FeeSchedule fees = load_fees(args).schedule;
    ViolationTracker tracker;
    std::set<std::string> skipped;
    std::vector<ViolationEpisode> all;
    std::size_t book_events = 0, trade_events = 0, stale_events = 0, rejected = 0;
    TimeMs first_ts = 0, last_ts = 0;

    auto record = [&](std::vector<ViolationEpisode> ended) {
        for (auto& e : ended) {
            if (episodes) {
                episodes->write(log::to_json(ViolationLog{e}));
            }
            all.push_back(std::move(e));
        }
    };

    while (auto item = source.next()) {
        const TimeMs ts = ts_of(item->event);
        first_ts = first_ts == 0 ? ts : first_ts;
        last_ts = std::max(last_ts, ts);
        if (std::holds_alternative<Trade>(item->event)) {
            ++trade_events;
            continue;
        }
        ++book_events;
        if (item->rung && !ladder.index_of(item->rung->market)) {
            if (!admit_rung(*item->rung, skipped)) {
                continue;
            }
            ladder.add_rung(item->rung->market, item->rung->strike);
        }
        if (std::holds_alternative<BookStale>(item->event)) {
            ++stale_events;
        }
        if (!ladder.apply(item->event) && std::holds_alternative<BookDelta>(item->event)) {
            ++rejected;
        }
        record(tracker.update(ts, find_violations(ladder, fees)));
    }
    record(tracker.finish(last_ts));

    std::size_t whole = 0, net_positive = 0;
    TimeMs violated_ms = 0;
    for (const auto& e : all) {
        whole += e.max_top_size >= 100 ? 1 : 0;
        net_positive += e.max_crossable_net > 0 ? 1 : 0;
        violated_ms += e.end - e.start;
    }
    std::cout << "session: " << book_events << " book events (" << stale_events << " stale, "
              << rejected << " deltas rejected), " << trade_events << " trades, " << ladder.size()
              << " rungs, " << io::format_rfc3339_ms(first_ts) << " to "
              << io::format_rfc3339_ms(last_ts) << "\n";
    std::cout << "violations: " << all.size() << " episodes, " << whole
              << " with at least 1 contract at the top, " << net_positive
              << " profitable after taker fees at their best; "
              << static_cast<double>(violated_ms) / 1000.0
              << " s violated in total (pairs summed)\n";
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
        return a.max_crossable_gross > b.max_crossable_gross;
    });
    if (!all.empty()) {
        std::cout << "largest by gross crossable value:\n";
        std::printf("  %-26s %-26s %8s %6s %10s %10s %12s %12s\n", "easy (ask)", "hard (bid)",
                    "start", "edge", "top", "crossable", "gross", "net");
    }
    for (std::size_t i = 0; i < std::min<std::size_t>(all.size(), 15); ++i) {
        const auto& e = all[i];
        std::printf("  %-26s %-26s %8s %5dc %10.2f %10.2f %12s %12s  (%.1fs)\n",
                    e.easy_market.c_str(), e.hard_market.c_str(),
                    io::format_rfc3339_ms(e.start).substr(11, 8).c_str(), e.max_edge / 100,
                    static_cast<double>(e.max_top_size) / 100.0,
                    static_cast<double>(e.max_crossable_size) / 100.0,
                    dollars(e.max_crossable_gross).c_str(), dollars(e.max_crossable_net).c_str(),
                    static_cast<double>(e.end - e.start) / 1000.0);
    }
    return 0;
}

int run_strategy(const app::Args& args, std::istream& session_file) {
    io::Config cfg;
    if (auto path = args.get("config")) {
        cfg = open_and<io::Config>(*path, io::load_config);
    }
    const ModelParams params = open_and<ModelParams>(args.require("params"), io::load_params);
    std::map<std::string, io::MarketInfo> markets;
    if (auto path = args.get("markets")) {
        for (auto& m : open_and<std::vector<io::MarketInfo>>(*path, io::load_markets)) {
            markets[m.ticker] = m;
        }
    }
    TimeMs close_ms = 0;
    for (const auto& [ticker, m] : markets) {
        close_ms = std::max(close_ms, m.close_ms);
    }
    if (close_ms > 0) {
        cfg.strategy.stop_quoting_at = close_ms - cfg.stop_before_close_ms;
    }
    if (auto q = args.get("queue")) {
        cfg.fill_sim.queue = io::parse_queue_model(*q);
    }
    if (auto l = args.get("limits")) {
        cfg.use_limits(*l);
    }
    if (auto m = args.get("fair-mode")) {
        const auto mode = fair_mode_from(*m);
        if (!mode) {
            throw std::runtime_error("--fair-mode must be mid_anchored or model");
        }
        cfg.strategy.fair_mode = *mode;
    }
    if (auto w = args.get("mid-weight")) {
        cfg.strategy.mid_weight = std::stod(*w);
        if (!(cfg.strategy.mid_weight >= 0 && cfg.strategy.mid_weight <= 1)) {
            throw std::runtime_error("--mid-weight must be in [0, 1]");
        }
    }
    const io::SeriesFees fees = load_fees(args);
    if (fees.series != cfg.series) {
        throw std::runtime_error("--series is " + fees.series + ", the config's series is " +
                                 cfg.series);
    }
    cfg.strategy.fees = fees.schedule;
    cfg.strategy.order_prefix = "replay";

    std::ofstream log_file(args.require("log"));
    if (!log_file) {
        throw std::runtime_error("cannot write " + args.require("log"));
    }
    log::EventLog event_log(log_file);
    Strategy strategy(cfg.strategy);
    FillSim sim(cfg.fill_sim, cfg.strategy.fees);
    io::SessionReader reader(session_file);
    io::ReplaySource source(reader, load_trades(args));
    std::set<std::string> skipped;
    std::size_t fills = 0;
    SizeCenti volume = 0;
    bool params_set = false;
    TimeMs last_ts = 0;

    // Logs an Output and hands its orders to the simulated exchange.
    auto execute = [&](const Output& out, TimeMs ts) {
        event_log.write(out);
        for (const Action& a : out.actions) {
            if (const auto* p = std::get_if<PlaceOrder>(&a)) {
                sim.place(*p, ts);
            } else {
                sim.cancel(std::get<CancelOrder>(a), ts);
            }
        }
    };
    auto deliver = [&](const std::vector<ExecReport>& reports) {
        for (const ExecReport& r : reports) {
            if (r.kind == ExecKind::kFill) {
                ++fills;
                volume += r.size_centi;
            }
            execute(strategy.on_exec(r), r.ts);
        }
    };

    event_log.write({{"t", 0},
                     {"kind", "run"},
                     {"mode", "replay"},
                     {"event", params.event},
                     {"queue", io::to_string(cfg.fill_sim.queue)},
                     {"latency_ms", cfg.fill_sim.latency_ms},
                     {"fees", io::to_json(fees)},
                     {"max_fair_market_gap", cfg.strategy.max_fair_market_gap},
                     {"fair", io::fair_json(cfg.strategy)},
                     {"limits", io::limits_json(cfg)},
                     {"params", io::params_json(params, std::nullopt)}});

    while (auto item = source.next()) {
        const TimeMs ts = ts_of(item->event);
        last_ts = std::max(last_ts, ts);
        deliver(sim.advance(ts));
        if (item->rung && !strategy.ladder().index_of(item->rung->market)) {
            if (!admit_rung(*item->rung, skipped)) {
                continue;
            }
            if (!params_set && item->rung->event != params.event) {
                throw std::runtime_error("params are for " + params.event + ", the session is " +
                                         item->rung->event);
            }
            execute(strategy.add_rung(ts, item->rung->market, item->rung->strike), ts);
        }
        if (!params_set) {
            // The forecast is made before the open (as_of), so it is known
            // from the first event on.
            execute(strategy.on_params(ts, params), ts);
            params_set = true;
        }
        if (const auto* t = std::get_if<Trade>(&item->event)) {
            deliver(sim.on_trade(*t));
        }
        execute(strategy.on_market(item->event), ts);
    }

    // End of the recording: cancel what rests, let the cancels land, and
    // settle what we hold if the results are known.
    execute(strategy.kill(last_ts, "end of session"), last_ts);
    deliver(sim.advance(std::numeric_limits<TimeMs>::max() / 2));
    std::size_t settled = 0;
    for (const auto& [market, pos] : strategy.inventory().positions()) {
        auto it = markets.find(market);
        if (it != markets.end() && (it->second.result == "yes" || it->second.result == "no")) {
            execute(strategy.settle(last_ts, market, it->second.result == "yes"), last_ts);
            ++settled;
        }
    }
    const Inventory& inv = strategy.inventory();
    std::cout << "replay " << params.event << ": " << fills << " fills, " << contracts(volume)
              << " contracts, fees " << dollars(inv.fees()) << ", ladder net "
              << contracts(inv.ladder_net_centi()) << " contracts\n";
    std::cout << (settled == inv.positions().size() ? "P&L after fees, settled: "
                                                    : "P&L after fees, open positions marked "
                                                      "to liquidation: ")
              << dollars(strategy.pnl()) << "\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const mm::app::Args args(argc, argv,
                                 {"session", "series", "trades", "episodes", "params", "markets",
                                  "config", "log", "queue", "limits", "fair-mode", "mid-weight"},
                                 {});
        // "-" reads the session from stdin. PMDE gzips a session recording
        // once it has gone two days unmodified (and daily segments once a
        // day old); reading gzip would take zlib, which is not a dependency
        // (CLAUDE.md), so a compressed file is piped: zcat x.gz | ... -
        const std::string path = args.require("session");
        if (path.ends_with(".gz")) {
            throw std::runtime_error(path + " is compressed: run zcat '" + path +
                                     "' | mm_replay --session - ...");
        }
        std::ifstream file;
        if (path != "-") {
            file.open(path);
            if (!file) {
                throw std::runtime_error("cannot open " + path);
            }
        }
        std::istream& session = path == "-" ? std::cin : file;
        return args.get("params") ? run_strategy(args, session) : run_consistency(args, session);
    } catch (const std::exception& e) {
        std::cerr << "mm_replay: " << e.what() << "\n";
        return 2;
    }
}
