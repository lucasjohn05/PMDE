// mm_alert: the alert strategy with real orders, or (the default) pretending.
//
//   mm_alert --alerts /opt/gas/state/alerts/posts.jsonl --config config/ladder-mm.json
//            --log events.jsonl --state state.json [--limits alert]
//            [--env prod|demo] [--kill-file KILL] [--dry-run | --live]
//
// Follows the gas listener's posts.jsonl. On a De Haan alert for one of
// the six states (the first for its state and day), buys up to 10 YES of
// the state's "Large increase" bucket for day X + 1 at 80c or less, with
// immediate-or-cancel orders, from T = max(received, open) + 2 s for 60
// minutes or to the close; holds to settlement (core/alert_taker.h,
// docs/alert-live.md). Every order passes core/risk first; the daily loss
// cap ($25 in the "alert" profile) stops new orders for the New York day.
//
// --dry-run is the default and sends nothing: its REST client is read-only
// and each order is filled from the live book as an immediate-or-cancel
// order would be, with Kalshi's taker fee. --live sends real orders; only
// the operator turns it on. Both need KALSHI_KEY_ID and KALSHI_KEY_PATH.
//
// Every fill is logged with its fee ({"kind": "fill"}; gas's weekly
// markouts read them). What each alert holds is kept in --state across
// restarts. Stops on the kill file, SIGINT or SIGTERM, or an order whose
// outcome the sender cannot know.

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>

#include "app/alert_feed.h"
#include "app/args.h"
#include "core/alert_taker.h"
#include "io/config.h"
#include "io/feeds.h"
#include "io/kalshi_rest.h"
#include "io/kalshi_ws.h"
#include "io/order_sender.h"
#include "io/series_fees.h"
#include "log/jsonl_writer.h"

namespace {

volatile std::sig_atomic_t g_signal = 0;
extern "C" void on_signal(int sig) { g_signal = sig; }

using namespace mm;
using nlohmann::json;

std::string subscribe(const std::vector<std::string>& channels,
                      const std::vector<std::string>& markets) {
    json params = {{"channels", channels}};
    if (!markets.empty()) {
        params["market_tickers"] = markets;
    }
    return json{{"id", 1}, {"cmd", "subscribe"}, {"params", params}}.dump();
}

// New complete lines of a file that only grows.
class Tail {
  public:
    explicit Tail(std::string path) : path_(std::move(path)) {}
    std::vector<std::string> lines() {
        std::vector<std::string> out;
        std::ifstream f(path_, std::ios::binary);
        if (!f) {
            return out;
        }
        f.seekg(0, std::ios::end);
        const auto end = static_cast<std::streamoff>(f.tellg());
        if (end < offset_) {
            offset_ = 0;  // replaced: read it again (alerts are deduplicated by key)
        }
        f.seekg(offset_);
        std::string buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::size_t start = 0;
        for (std::size_t nl; (nl = buf.find('\n', start)) != std::string::npos; start = nl + 1) {
            out.push_back(buf.substr(start, nl - start));
        }
        offset_ += static_cast<std::streamoff>(start);  // a partial last line waits
        return out;
    }

  private:
    std::string path_;
    std::streamoff offset_ = 0;
};

void write_state(const std::string& path, const app::AlertState& s) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << app::to_json(s).dump(1) << "\n";
        if (!f) {
            throw std::runtime_error("cannot write " + tmp);
        }
    }
    std::filesystem::rename(tmp, path);
}

int run(const app::Args& args) {
    const bool live = args.flag("live");
    if (live && args.flag("dry-run")) {
        throw std::invalid_argument("--live and --dry-run together");
    }
    const std::string mode = live ? "live" : "dry_run";
    const std::string env = args.get("env").value_or("prod");
    if (env != "prod" && env != "demo") {
        throw std::invalid_argument("--env must be prod or demo");
    }
    const auto creds = io::credentials_from_env();
    if (!creds) {
        throw std::runtime_error("set KALSHI_KEY_ID and KALSHI_KEY_PATH");
    }
    const std::string rest_url = env == "prod" ? io::kProductionRestUrl : io::kDemoRestUrl;
    const std::string ws_url = env == "prod" ? io::kProductionWsUrl : io::kDemoWsUrl;

    io::Config cfg;
    {
        std::ifstream f(args.require("config"));
        if (!f) {
            throw std::runtime_error("cannot open " + args.require("config"));
        }
        cfg = io::load_config(f);
    }
    cfg.use_limits(args.get("limits").value_or("alert"));
    const RiskLimits limits = cfg.strategy.risk;
    const AlertRule rule;

    io::KalshiRest reader(rest_url, io::Signer(*creds), io::OrderPermission::kReadOnly);
    // The most the limits let us hold at once, every contract at the limit.
    const Money worst = static_cast<Money>(limits.max_net_exposure) * rule.limit;
    const Money balance = reader.balance().cash;
    std::cerr << "mm_alert: " << (live ? "LIVE" : "dry run") << ", limits \"" << cfg.limits_profile
              << "\": worst case $" << worst / 10000 << " held, balance $" << balance / 10000
              << "\n";
    if (live && worst > balance) {
        throw std::runtime_error("the limits allow $" + std::to_string(worst / 10000) +
                                 " held, over the balance: lower max_net_exposure or deposit");
    }

    const std::string state_path = args.require("state");
    app::AlertState state;
    if (std::ifstream f(state_path); f) {
        state = app::alert_state_from_json(json::parse(f));
    }
    std::ofstream log_file(args.require("log"), std::ios::app);
    if (!log_file) {
        throw std::runtime_error("cannot write " + args.require("log"));
    }
    log::JsonlWriter log(log_file);
    const TimeMs start = io::system_clock_ms();
    const std::string prefix = "al" + std::to_string(start / 1000);
    log.write(
        {{"t", start},
         {"kind", "run"},
         {"mode", mode},
         {"env", env},
         {"order_prefix", prefix},
         {"limits", io::limits_json(cfg)},
         {"rule", {{"limit", rule.limit}, {"size", rule.size}, {"window_ms", rule.window_ms}}},
         {"collateral", {{"worst_e4", worst}, {"balance_e4", balance}}}});

    AlertTaker taker(rule, limits, prefix);
    const std::string yesterday = app::ny_date(start - 86'400'000);
    for (const auto& [key, v] : state.alerts) {
        if (v.first.day >= yesterday) {  // older ones have settled
            taker.add(v.first, v.second);
        }
    }
    if (!state.killed_day.empty()) {
        taker.kill(state.killed_day);
    }

    std::map<std::string, FeeSchedule> fees;  // by series
    auto fees_of = [&](const std::string& market) {
        const std::string series = market.substr(0, market.find('-'));
        if (!fees.count(series)) {
            fees[series] = io::series_fees_from_json(reader.series(series)).schedule;
        }
        return fees[series];
    };
    auto save = [&] {
        for (const auto& [key, h] : taker.holdings()) {
            state.alerts[key] = {*taker.alert(key), h};
        }
        write_state(state_path, state);
    };

    io::LiveQueue queue(10000);
    std::unique_ptr<io::KalshiRest> sender_rest;
    std::unique_ptr<io::OrderSender> sender;
    if (live) {
        sender_rest = std::make_unique<io::KalshiRest>(rest_url, io::Signer(*creds),
                                                       io::OrderPermission::kAllowOrders);
        sender = std::make_unique<io::OrderSender>(*sender_rest, queue);
        sender->start();
    }
    const io::Signer ws_signer(*creds);

    // One market-data connection per market in its window.
    struct Conn {
        std::unique_ptr<io::MarketFeed> feed;
        std::unique_ptr<io::KalshiWs> ws;
    };
    std::map<std::string, Conn> conns;
    std::unique_ptr<io::KalshiWs> user_ws;
    io::UserFeed user_feed(queue, [&user_ws](const std::string& why) { user_ws->resync(why); });
    bool user_up = false;
    if (live) {
        user_ws = std::make_unique<io::KalshiWs>(
            ws_url, &ws_signer, subscribe({"fill"}, {}),
            io::WsCallbacks{
                [&](TimeMs now) { user_feed.on_open(now); },
                [&](const std::string& t, TimeMs now) { user_feed.on_text(t, now); },
                [&](const std::string& why, TimeMs now) { user_feed.on_lost(why, now); },
                {}});
        user_ws->start();
    }
    struct StopAll {
        std::map<std::string, Conn>& conns;
        std::unique_ptr<io::KalshiWs>& user;
        ~StopAll() {
            for (auto& [m, c] : conns) {
                c.ws->stop();
            }
            if (user) {
                user->stop();
            }
        }
    } stop_all{conns, user_ws};

    auto log_fill = [&](const std::string& alert, const std::string& market, TimeMs ts, Price price,
                        SizeCenti size, Money fee, const std::string& order_id) {
        log.write({{"t", ts},
                   {"kind", "fill"},
                   {"mode", mode},
                   // Live fills come only from Kalshi's fill feed; a dry
                   // run's from simulate_take (Q17's check reads this).
                   {"source", live ? "fill_feed" : "simulated"},
                   {"alert", alert},
                   {"market", market},
                   {"order_id", order_id},
                   {"price", price},
                   {"size_centi", size},
                   {"fee_e4", fee}});
    };

    // Alerts waiting for their market to be listed: key -> next try.
    std::map<std::string, std::pair<app::AlertCandidate, TimeMs>> pending;
    Tail tail(args.require("alerts"));
    for (const auto& line : tail.lines()) {  // the backlog: only alerts still in their window
        try {
            for (auto& c : app::parse_post(json::parse(line))) {
                if (!taker.alert(c.key) && c.recv_ms >= start - rule.window_ms) {
                    pending[c.key] = {c, 0};
                }
            }
        } catch (const json::exception&) {
        }
    }

    const std::string kill_file = args.get("kill-file").value_or("KILL");
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::cerr << "mm_alert: following " << args.require("alerts") << ". Kill: touch " << kill_file
              << " or Ctrl-C.\n";
    bool fatal = false;
    TimeMs last_scan = 0;
    while (!g_signal && !fatal && !std::filesystem::exists(kill_file)) {
        TimeMs now = io::system_clock_ms();
        if (now - last_scan >= 500) {
            last_scan = now;
            for (const auto& line : tail.lines()) {
                try {
                    for (auto& c : app::parse_post(json::parse(line))) {
                        if (!taker.alert(c.key) && !pending.count(c.key)) {
                            pending[c.key] = {c, 0};
                            log.write({{"t", now},
                                       {"kind", "alert"},
                                       {"alert", c.key},
                                       {"recv_ms", c.recv_ms}});
                        }
                    }
                } catch (const json::exception& e) {
                    log.write({{"t", now},
                               {"kind", "error"},
                               {"detail", std::string("posts.jsonl: ") + e.what()}});
                }
            }
            for (auto it = pending.begin(); it != pending.end();) {
                auto& [c, next] = it->second;
                if (now < next) {
                    ++it;
                    continue;
                }
                const std::string market = app::li_market(c.state, c.day_x);
                try {
                    TimeMs open_ms = 0, close_ms = 0;
                    for (const auto& m : reader.event_markets(app::event_of_market(market))) {
                        if (m.ticker == market) {
                            open_ms = m.open_ms;
                            close_ms = m.close_ms;
                        }
                    }
                    if (close_ms == 0) {
                        throw std::runtime_error(market + " not listed yet");
                    }
                    const AlertSpec spec{c.key, market, c.day_x, c.recv_ms, open_ms, close_ms};
                    taker.add(spec);
                    log.write({{"t", now},
                               {"kind", "alert_added"},
                               {"alert", c.key},
                               {"market", market},
                               {"open_ms", open_ms},
                               {"close_ms", close_ms}});
                    save();
                    it = pending.erase(it);
                } catch (const std::exception& e) {
                    if (now - c.recv_ms > 86'400'000) {
                        log.write({{"t", now},
                                   {"kind", "alert_dropped"},
                                   {"alert", c.key},
                                   {"detail", e.what()}});
                        it = pending.erase(it);
                    } else {
                        next = now + 60'000;
                        ++it;
                    }
                }
            }
            // Book connections for the markets in their window.
            const auto wanted = taker.markets_wanted(now);
            for (auto it = conns.begin(); it != conns.end();) {
                if (std::find(wanted.begin(), wanted.end(), it->first) == wanted.end()) {
                    it->second.ws->stop();
                    it = conns.erase(it);
                } else {
                    ++it;
                }
            }
            for (const auto& m : wanted) {
                if (conns.count(m)) {
                    continue;
                }
                Conn& c = conns[m];
                c.feed = std::make_unique<io::MarketFeed>(
                    std::vector<std::string>{m}, queue,
                    [&c](const std::string& why) { c.ws->resync(why); });
                io::MarketFeed* feed = c.feed.get();
                c.ws = std::make_unique<io::KalshiWs>(
                    ws_url, &ws_signer, subscribe({"orderbook_delta"}, {m}),
                    io::WsCallbacks{
                        [feed](TimeMs t) { feed->on_open(t); },
                        [feed](const std::string& s, TimeMs t) { feed->on_text(s, t); },
                        [feed](const std::string& why, TimeMs t) { feed->on_lost(why, t); },
                        [feed](TimeMs t) { feed->on_tick(t); }});
                c.ws->start();
            }
        }

        if (auto e = queue.pop_for(std::chrono::milliseconds(100))) {
            now = io::system_clock_ms();
            if (const auto* me = std::get_if<MarketEvent>(&*e)) {
                taker.on_market(*me);
            } else if (const auto* f = std::get_if<io::WsFill>(&*e)) {
                if (const auto alert =
                        taker.on_fill(f->client_order_id, f->yes_price, f->count, f->fee)) {
                    log_fill(*alert, f->market, f->ts, f->yes_price, f->count, f->fee, f->order_id);
                    save();
                }
            } else if (const auto* s = std::get_if<io::FeedStatus>(&*e)) {
                if (s->feed == "user") {
                    if (s->up && !user_up) {
                        // Back up: fills missed while down would make us
                        // think we hold less than we do. Compare with
                        // Kalshi; any difference stops the day.
                        try {
                            const auto held = taker.holdings();
                            for (const auto& p : reader.positions()) {
                                for (const auto& [key, h] : held) {
                                    if (taker.alert(key)->market == p.market &&
                                        p.position > h.filled_centi) {
                                        taker.kill(app::ny_date(now));
                                        log.write({{"t", now},
                                                   {"kind", "killed"},
                                                   {"alert", key},
                                                   {"detail", "Kalshi shows " +
                                                                  std::to_string(p.position) +
                                                                  " centi-contracts, we know " +
                                                                  std::to_string(h.filled_centi)}});
                                    }
                                }
                            }
                        } catch (const std::exception& ex) {
                            taker.kill(app::ny_date(now));
                            log.write({{"t", now},
                                       {"kind", "killed"},
                                       {"detail", std::string("positions: ") + ex.what()}});
                        }
                    }
                    user_up = s->up;
                    log.write({{"t", now},
                               {"kind", "feed"},
                               {"feed", s->feed},
                               {"up", s->up},
                               {"reason", s->reason}});
                }
            } else if (const auto* r = std::get_if<io::SenderReport>(&*e)) {
                const ExecReport& x = r->report;
                if (x.kind == ExecKind::kAck) {
                    taker.on_done(x.client_id, r->filled);
                    log.write({{"t", now},
                               {"kind", "order_done"},
                               {"client_id", x.client_id},
                               {"order_id", r->order_id},
                               {"filled_centi", r->filled}});
                } else if (x.kind == ExecKind::kReject) {
                    taker.on_done(x.client_id, 0, x.reason);
                    log.write({{"t", now},
                               {"kind", "order_rejected"},
                               {"client_id", x.client_id},
                               {"reason", x.reason}});
                }
                save();
            } else if (const auto* fe = std::get_if<io::SenderFatal>(&*e)) {
                log.write({{"t", now}, {"kind", "fatal"}, {"detail", fe->reason}});
                fatal = true;
            }
        }

        now = io::system_clock_ms();
        const std::string today = app::ny_date(now);
        const AlertStep step = taker.poll(now, today, !live || user_up);
        for (const auto& n : step.notes) {
            log.write({{"t", n.t}, {"kind", n.kind}, {"alert", n.alert}, {"detail", n.detail}});
            if (n.kind == "killed") {
                state.killed_day = today;
            }
        }
        for (const auto& o : step.orders) {
            log.write({{"t", now},
                       {"kind", "order"},
                       {"mode", mode},
                       {"client_id", o.client_id},
                       {"market", o.market},
                       {"price", o.price},
                       {"size", o.size},
                       {"tif", "ioc"}});
            if (live) {
                sender->submit(io::SendPlace{o});
                continue;
            }
            // Dry run: what an immediate-or-cancel order would take now.
            SizeCenti took = 0;
            const OrderBook* b = taker.book(o.market);
            for (const SimFill& f : simulate_take(*b, o, fees_of(o.market))) {
                const auto alert = taker.on_fill(o.client_id, f.price, f.size, f.fee);
                log_fill(*alert, o.market, now, f.price, f.size, f.fee, "");
                took += f.size;
            }
            taker.on_done(o.client_id, took);
        }
        if (!step.notes.empty() || !step.orders.empty()) {
            save();
        }
    }

    if (sender) {
        sender->stop();
    }
    while (auto e = queue.pop_for(std::chrono::milliseconds(0))) {
        if (const auto* f = std::get_if<io::WsFill>(&*e)) {
            if (const auto alert =
                    taker.on_fill(f->client_order_id, f->yes_price, f->count, f->fee)) {
                log_fill(*alert, f->market, f->ts, f->yes_price, f->count, f->fee, f->order_id);
            }
        } else if (const auto* r = std::get_if<io::SenderReport>(&*e)) {
            taker.on_done(r->report.client_id, r->filled);
        }
    }
    save();
    log.write({{"t", io::system_clock_ms()},
               {"kind", "exit"},
               {"pnl_today_e4", taker.pnl(app::ny_date(io::system_clock_ms()))},
               {"fatal", fatal}});
    return fatal ? 3 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const mm::app::Args args(argc, argv,
                                 {"alerts", "config", "log", "state", "env", "kill-file", "limits"},
                                 {"live", "dry-run"});
        return run(args);
    } catch (const std::exception& e) {
        std::cerr << "mm_alert: " << e.what() << "\n";
        return 2;
    }
}
