// mm_live: quotes one KXAAAGASD event live, or (the default) pretends to.
//
//   mm_live --params EVENT.params.json --config config/ladder-mm.json --log events.jsonl
//           [--limits small|full] [--env prod|demo] [--kill-file KILL]
//           [--dry-run | --live]
//
// The limits are the config's active profile ("small" by default), or
// --limits. At startup the worst-case collateral those limits allow on
// this ladder (core/risk.h, worst_case_collateral) is compared with the
// account balance: --live refuses to start if it is larger.
//
// --dry-run is the default and sends nothing: its REST client is read-only
// and orders go to the fill simulator, filled by live trades (README,
// "Paper fills"). --live sends real orders; only the operator turns it on.
// Both need KALSHI_KEY_ID and KALSHI_KEY_PATH: Kalshi's websocket requires
// a signed connection.
//
// Stops, cancelling everything first, on: the kill file appearing, SIGINT
// or SIGTERM, the daily loss cap, the market's close, or an order whose
// outcome the sender cannot know. Threads: one I/O thread per websocket
// (market data; live, also our fills), one REST thread for orders (live),
// and this one, which runs the Strategy. See app/live_loop.h.

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>

#include "app/args.h"
#include "app/live_loop.h"
#include "io/config.h"
#include "io/feeds.h"
#include "io/kalshi_rest.h"
#include "io/kalshi_ws.h"
#include "io/order_sender.h"
#include "io/rfc3339.h"
#include "io/series_fees.h"

namespace {

volatile std::sig_atomic_t g_signal = 0;
extern "C" void on_signal(int sig) { g_signal = sig; }

using namespace mm;
using nlohmann::json;

template <typename T>
T load_file(const std::string& path, T (*load)(std::istream&)) {
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("cannot open " + path);
    }
    return load(f);
}

std::string subscribe(const std::vector<std::string>& channels,
                      const std::vector<std::string>& markets) {
    return json{{"id", 1},
                {"cmd", "subscribe"},
                {"params", {{"channels", channels}, {"market_tickers", markets}}}}
        .dump();
}

int run(const app::Args& args) {
    const bool live = args.flag("live");
    if (live && args.flag("dry-run")) {
        throw std::invalid_argument("--live and --dry-run together");
    }
    const std::string env = args.get("env").value_or("prod");
    if (env != "prod" && env != "demo") {
        throw std::invalid_argument("--env must be prod or demo");
    }
    const auto creds = io::credentials_from_env();
    if (!creds) {
        throw std::runtime_error(
            "set KALSHI_KEY_ID and KALSHI_KEY_PATH: Kalshi's websocket needs them, even for a "
            "dry run");
    }
    const std::string rest_url = env == "prod" ? io::kProductionRestUrl : io::kDemoRestUrl;
    const std::string ws_url = env == "prod" ? io::kProductionWsUrl : io::kDemoWsUrl;

    // Required: without it the limits would be the code's defaults, not a
    // profile anyone chose.
    io::Config cfg = load_file<io::Config>(args.require("config"), io::load_config);
    if (auto l = args.get("limits")) {
        cfg.use_limits(*l);
    }
    if (cfg.limits_profile.empty()) {
        throw std::runtime_error("the config has no risk profiles");
    }
    const ModelParams params = load_file<ModelParams>(args.require("params"), io::load_params);

    // One REST client per thread: this one reads, on this thread.
    io::KalshiRest reader(rest_url, io::Signer(*creds), io::OrderPermission::kReadOnly);
    std::vector<io::RungInfo> rungs;
    for (auto& m : reader.event_markets(params.event)) {
        if (m.strike_type == "greater" && (m.status == "active" || m.status == "open")) {
            rungs.push_back(std::move(m));
        }
    }
    if (rungs.empty()) {
        throw std::runtime_error("no open greater-than markets on " + params.event);
    }
    std::sort(rungs.begin(), rungs.end(),
              [](const auto& a, const auto& b) { return a.strike < b.strike; });
    std::vector<std::string> tickers;
    TimeMs close_ms = 0;
    TimeMs open_ms = rungs.front().open_ms;
    for (const auto& r : rungs) {
        tickers.push_back(r.ticker);
        close_ms = std::max(close_ms, r.close_ms);
        open_ms = std::min(open_ms, r.open_ms);
    }
    // A forecast from before this session's day is not this session's.
    const auto stale = params_stale(params, open_ms, io::system_clock_ms());
    std::cerr << "mm_live: params for " << params.event << " as of "
              << io::format_rfc3339_ms(params.as_of) << ", session opened "
              << io::format_rfc3339_ms(open_ms) << (stale ? ": STALE, " + *stale : "") << "\n";
    if (live && stale) {
        throw std::runtime_error("params file is stale (" + *stale + "): write today's");
    }
    {
        std::vector<StrikeE4> strikes;
        for (const auto& r : rungs) {
            strikes.push_back(r.strike);
        }
        int quotable = 0, outside = 0, missing = 0, moved = 0;
        Price most = 0;
        for (const StrikeFair& f : price_ladder(params, strikes)) {
            quotable += f.quotable();
            outside += f.why == NoFair::kOutsideFittedRange;
            missing += f.why == NoFair::kNoForecast;
            moved += f.moved != 0;
            most = std::max(most, std::abs(f.moved));
        }
        std::cerr << "mm_live: " << quotable << " of " << strikes.size() << " strikes quotable ("
                  << outside << " outside the fitted range " << params.fitted_lo_c << "c to "
                  << params.fitted_hi_c << "c, " << missing << " with no forecast); "
                  << "the isotonic fit moved " << moved << ", by up to " << most << " bps\n";
    }
    // Fees: from Kalshi, for the event's own series, or not at all.
    const std::string series = reader.event(params.event).value("series_ticker", "");
    if (series != cfg.series) {
        throw std::runtime_error(params.event + " belongs to series \"" + series +
                                 "\", the config's series is " + cfg.series);
    }
    const io::SeriesFees fees = io::series_fees_from_json(reader.series(series));
    io::check_fee_changes(reader.series_fee_changes(series), reader.event_fee_changes(params.event),
                          io::system_clock_ms(), close_ms);
    cfg.strategy.fees = fees.schedule;
    std::cerr << "mm_live: fees " << io::describe(fees) << "\n";

    auto ladder_positions = [&reader, &tickers] {
        std::map<std::string, SizeCenti> out;
        for (const auto& p : reader.positions()) {
            if (std::find(tickers.begin(), tickers.end(), p.market) != tickers.end()) {
                out[p.market] = p.position;
            }
        }
        return out;
    };
    // Can the account fund the worst case these limits allow? Live, the
    // balance is all free: positions and resting orders must be zero.
    const Money worst = worst_case_collateral(cfg.strategy.risk, tickers.size());
    const Money balance = reader.balance().cash;
    const bool fits = worst <= balance;
    auto money = [](Money m) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "$%lld.%02lld", static_cast<long long>(m / 10000),
                      static_cast<long long>(m % 10000 / 100));
        return std::string(buf);
    };
    std::cerr << "mm_live: limits \"" << cfg.limits_profile << "\": worst-case collateral "
              << money(worst) << " on " << tickers.size() << " strikes, balance " << money(balance)
              << (fits ? "" : ": DOES NOT FIT") << "\n";
    if (live && !fits) {
        throw std::runtime_error("worst-case collateral " + money(worst) + " for limits \"" +
                                 cfg.limits_profile + "\" is over the balance " + money(balance) +
                                 ": use smaller limits or deposit");
    }
    if (live) {
        // Start from a clean slate, so the inventory matches the exchange.
        if (const auto held = ladder_positions(); !held.empty()) {
            throw std::runtime_error("open positions on " + params.event + " (" +
                                     held.begin()->first +
                                     "...): close them or wait for settlement first");
        }
        if (const auto resting = reader.resting_orders(params.event); !resting.empty()) {
            throw std::runtime_error(std::to_string(resting.size()) + " resting order(s) on " +
                                     params.event + ": cancel them first");
        }
    }

    const TimeMs start = io::system_clock_ms();
    cfg.strategy.order_prefix = "mm" + std::to_string(start / 1000);  // unique per run
    cfg.strategy.stop_quoting_at = close_ms - cfg.stop_before_close_ms;
    // Only orders actually sent rest in Kalshi's book: a dry run's are
    // simulated, so its anchor mid takes nothing off (open-questions Q16).
    cfg.strategy.book_has_own_orders = live;

    std::ofstream log_file(args.require("log"), std::ios::app);
    if (!log_file) {
        throw std::runtime_error("cannot write " + args.require("log"));
    }
    log::EventLog log(log_file);
    log.write(json{{"t", start},
                   {"kind", "run"},
                   {"mode", live ? "live" : "dry_run"},
                   {"env", env},
                   {"event", params.event},
                   {"markets", tickers},
                   {"order_prefix", cfg.strategy.order_prefix},
                   {"close", io::format_rfc3339_ms(close_ms)},
                   {"queue", io::to_string(cfg.fill_sim.queue)},
                   {"latency_ms", cfg.fill_sim.latency_ms},
                   {"fees", io::to_json(fees)},
                   {"max_fair_market_gap", cfg.strategy.max_fair_market_gap},
                   {"fair", io::fair_json(cfg.strategy)},
                   {"limits", io::limits_json(cfg)},
                   {"collateral",
                    {{"worst_e4", worst},
                     {"balance_e4", balance},
                     {"strikes", tickers.size()},
                     {"fits", fits}}},
                   {"params", io::params_json(params, stale)}});

    Strategy strategy(cfg.strategy);
    for (const auto& r : rungs) {
        log.write(strategy.add_rung(start, r.ticker, r.strike));
    }
    log.write(strategy.on_params(start, params));  // no book is trusted yet: no orders

    io::LiveQueue queue(10000);
    std::unique_ptr<io::KalshiRest> sender_rest;
    std::unique_ptr<io::OrderSender> sender;
    if (live) {
        sender_rest = std::make_unique<io::KalshiRest>(rest_url, io::Signer(*creds),
                                                       io::OrderPermission::kAllowOrders);
        sender = std::make_unique<io::OrderSender>(*sender_rest, queue);
        sender->start();
    }
    app::LiveConfig lc;
    lc.dry_run = !live;
    lc.kill_file = args.get("kill-file").value_or("KILL");
    lc.sim = cfg.fill_sim;
    lc.fees = cfg.strategy.fees;
    lc.close_ms = close_ms;
    lc.order_prefix = cfg.strategy.order_prefix;
    app::LiveLoop loop(
        strategy, log, lc,
        live ? app::LiveLoop::Send([&sender](io::SendAction a) { sender->submit(std::move(a)); })
             : app::LiveLoop::Send{},
        live ? app::LiveLoop::Positions(ladder_positions) : app::LiveLoop::Positions{});

    const io::Signer ws_signer(*creds);
    std::unique_ptr<io::KalshiWs> market_ws, user_ws;
    io::MarketFeed market_feed(tickers, queue,
                               [&market_ws](const std::string& why) { market_ws->resync(why); });
    io::UserFeed user_feed(queue, [&user_ws](const std::string& why) { user_ws->resync(why); });
    market_ws = std::make_unique<io::KalshiWs>(
        ws_url, &ws_signer, subscribe({"orderbook_delta", "trade"}, tickers),
        io::WsCallbacks{[&](TimeMs now) { market_feed.on_open(now); },
                        [&](const std::string& t, TimeMs now) { market_feed.on_text(t, now); },
                        [&](const std::string& why, TimeMs now) { market_feed.on_lost(why, now); },
                        [&](TimeMs now) { market_feed.on_tick(now); }});
    if (live) {
        user_ws = std::make_unique<io::KalshiWs>(
            ws_url, &ws_signer, subscribe({"fill", "user_orders"}, tickers),
            io::WsCallbacks{
                [&](TimeMs now) { user_feed.on_open(now); },
                [&](const std::string& t, TimeMs now) { user_feed.on_text(t, now); },
                [&](const std::string& why, TimeMs now) { user_feed.on_lost(why, now); },
                {}});
    }

    // Stops the websockets before the feeds they call are destroyed, also
    // when something throws.
    struct StopFeeds {
        std::unique_ptr<io::KalshiWs>& a;
        std::unique_ptr<io::KalshiWs>& b;
        ~StopFeeds() {
            for (auto* ws : {a.get(), b.get()}) {
                if (ws) {
                    ws->stop();
                }
            }
        }
    } stop_feeds{market_ws, user_ws};

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::cerr << "mm_live: " << (live ? "LIVE" : "dry run") << " on " << params.event << ", "
              << tickers.size() << " rungs, closes " << io::format_rfc3339_ms(close_ms)
              << ". Kill: touch " << lc.kill_file << " or Ctrl-C.\n";
    loop.start(start);
    market_ws->start();
    if (user_ws) {
        user_ws->start();
    }
    TimeMs last_tick = 0;
    for (TimeMs now = io::system_clock_ms(); !loop.finished(now); now = io::system_clock_ms()) {
        if (g_signal) {
            loop.request_kill();
        }
        if (auto e = queue.pop_for(std::chrono::milliseconds(100))) {
            loop.handle(*e, io::system_clock_ms());
        }
        now = io::system_clock_ms();
        if (now - last_tick >= 100) {
            loop.tick(now);
            last_tick = now;
        }
    }

    // Stop the feeds, let the sender send the cancels it was given, and
    // log what came back.
    market_ws->stop();
    if (user_ws) {
        user_ws->stop();
    }
    if (sender) {
        sender->stop();
    }
    while (auto e = queue.pop_for(std::chrono::milliseconds(0))) {
        loop.handle(*e, io::system_clock_ms());
    }
    const TimeMs end = io::system_clock_ms();
    log.write(json{{"t", end},
                   {"kind", "exit"},
                   {"pnl_e4", strategy.pnl()},
                   {"fees_e4", strategy.inventory().fees()},
                   {"open_orders", strategy.orders().orders().size()},
                   {"market_drops", market_feed.drops()}});
    std::cerr << "mm_live: stopped. P&L after fees, marked to liquidation: "
              << static_cast<double>(strategy.pnl()) / 10000.0 << " dollars; "
              << strategy.orders().orders().size() << " order(s) not confirmed cancelled\n";
    return strategy.orders().orders().empty() ? 0 : 3;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const mm::app::Args args(argc, argv,
                                 {"params", "config", "log", "env", "kill-file", "limits"},
                                 {"live", "dry-run"});
        return run(args);
    } catch (const std::exception& e) {
        std::cerr << "mm_live: " << e.what() << "\n";
        return 2;
    }
}
