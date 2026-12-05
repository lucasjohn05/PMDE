// mm_replay: runs a PMDE session recording through the same core code the
// live trader uses.
//
//   mm_replay --session opens/sessions/KXAAAGASD/KXAAAGASD-26DEC05.jsonl \
//             [--trades trades.jsonl] [--episodes episodes.jsonl]
//
// It rebuilds every rung's book and, after each book change, looks for
// places the ladder contradicts itself (core/consistency.h). Each
// violation is tracked from when it appears to when it is gone, written
// as one JSON line to --episodes, and summarised on stdout.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "app/args.h"
#include "core/consistency.h"
#include "core/ladder.h"
#include "io/replay_reader.h"
#include "io/rfc3339.h"
#include "log/jsonl_writer.h"

namespace {

using namespace mm;

nlohmann::json episode_json(const ViolationEpisode& e) {
    return {
        {"kind", "violation"},
        {"easy_market", e.easy_market},
        {"hard_market", e.hard_market},
        {"easy_strike_e4", e.easy_strike},
        {"hard_strike_e4", e.hard_strike},
        {"start_ms", e.start},
        {"end_ms", e.end},
        {"start", io::format_rfc3339_ms(e.start)},
        {"duration_ms", e.end - e.start},
        {"open_at_end", e.open_at_end},
        {"updates", e.updates},
        {"first_edge_bps", e.first_edge},
        {"first_top_size_centi", e.first_top_size},
        {"max_edge_bps", e.max_edge},
        {"max_top_size_centi", e.max_top_size},
        {"max_crossable_size_centi", e.max_crossable_size},
        {"max_crossable_gross", e.max_crossable_gross},
        {"max_crossable_net", e.max_crossable_net},
    };
}

std::string dollars(Money m) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%s$%lld.%04lld", m < 0 ? "-" : "",
                  static_cast<long long>((m < 0 ? -m : m) / 10000),
                  static_cast<long long>((m < 0 ? -m : m) % 10000));
    return buf;
}

int run(const app::Args& args) {
    std::ifstream session_file(args.require("session"));
    if (!session_file) {
        std::cerr << "mm_replay: cannot open " << args.require("session") << "\n";
        return 2;
    }
    std::vector<Trade> trades;
    if (auto path = args.get("trades")) {
        std::ifstream f(*path);
        if (!f) {
            std::cerr << "mm_replay: cannot open " << *path << "\n";
            return 2;
        }
        trades = io::read_trades(f);
    }
    std::ofstream episodes_file;
    std::optional<log::JsonlWriter> episodes;
    if (auto path = args.get("episodes")) {
        episodes_file.open(*path);
        if (!episodes_file) {
            std::cerr << "mm_replay: cannot write " << *path << "\n";
            return 2;
        }
        episodes.emplace(episodes_file);
    }

    io::SessionReader reader(session_file);
    io::ReplaySource source(reader, std::move(trades));
    Ladder ladder;
    const FeeSchedule fees;
    ViolationTracker tracker;
    std::set<std::string> skipped_markets;
    std::vector<ViolationEpisode> all;
    std::size_t book_events = 0, trade_events = 0, stale_events = 0, rejected = 0;
    TimeMs first_ts = 0, last_ts = 0;

    auto record = [&](std::vector<ViolationEpisode> ended) {
        for (auto& e : ended) {
            if (episodes) {
                episodes->write(episode_json(e));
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
            // Only "greater" rungs make a ladder; anything else is reported
            // and left out rather than guessed at.
            if (item->rung->strike_type != "greater") {
                if (skipped_markets.insert(item->rung->market).second) {
                    std::cerr << "mm_replay: skipping " << item->rung->market << " (strike_type \""
                              << item->rung->strike_type << "\")\n";
                }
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

    // Summary.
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

}  // namespace

int main(int argc, char** argv) {
    try {
        const mm::app::Args args(argc, argv, {"session", "trades", "episodes"}, {});
        return run(args);
    } catch (const std::exception& e) {
        std::cerr << "mm_replay: " << e.what() << "\n";
        return 2;
    }
}
