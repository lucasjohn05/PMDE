#include "app/live_loop.h"

#include <filesystem>

namespace mm::app {

namespace {

template <class... F>
struct Overload : F... {
    using F::operator()...;
};
template <class... F>
Overload(F...) -> Overload<F...>;

}  // namespace

LiveLoop::LiveLoop(Strategy& strategy, log::EventLog& log, LiveConfig cfg, Send send,
                   Positions positions)
    : s_(strategy),
      log_(log),
      cfg_(std::move(cfg)),
      send_(std::move(send)),
      positions_(std::move(positions)) {
    if (!cfg_.fees.is_set()) {
        throw std::invalid_argument("live loop: no fee schedule (it comes from the series API)");
    }
    if (cfg_.dry_run) {
        sim_.emplace(cfg_.sim, cfg_.fees);
    } else if (!send_ || !positions_) {
        throw std::invalid_argument("live mode needs a sender and a positions source");
    }
}

void LiveLoop::start(TimeMs now) {
    if (!cfg_.dry_run) {
        execute(s_.halt(now + offset_, "waiting for the user feed"), now);
    }
}

void LiveLoop::execute(const Output& out, TimeMs now) {
    log_.write(out);
    for (const Action& a : out.actions) {
        if (const auto* p = std::get_if<PlaceOrder>(&a)) {
            if (sim_) {
                sim_->place(*p, now + offset_);
            } else {
                send_(io::SendPlace{*p});
            }
        } else {
            const auto& c = std::get<CancelOrder>(a);
            if (sim_) {
                sim_->cancel(c, now + offset_);
            } else if (auto it = order_ids_.find(c.client_id); it != order_ids_.end()) {
                send_(io::SendCancel{c.client_id, it->second, c.market});
            } else {
                deferred_[c.client_id] = c;  // sent once the ack brings the order id
            }
        }
    }
}

void LiveLoop::exec(const ExecReport& r, TimeMs now) { execute(s_.on_exec(r), now); }

void LiveLoop::kill(TimeMs now, const std::string& reason) {
    if (!s_.killed()) {
        killed_at_ = now;
    }
    execute(s_.kill(now + offset_, reason), now);
}

void LiveLoop::learn(const std::string& client_id, const std::string& order_id) {
    if (client_id.empty() || order_id.empty()) {
        return;
    }
    order_ids_[client_id] = order_id;
    client_ids_[order_id] = client_id;
    if (auto it = deferred_.find(client_id); it != deferred_.end()) {
        send_(io::SendCancel{client_id, order_id, it->second.market});
        deferred_.erase(it);
    }
}

void LiveLoop::reconcile(TimeMs now) {
    last_reconcile_ = now;
    std::map<std::string, SizeCenti> theirs;
    try {
        theirs = positions_();
    } catch (const std::exception& e) {
        log_line({{"t", now + offset_}, {"kind", "reconcile"}, {"ok", false}, {"error", e.what()}});
        return;  // stay halted; tick retries
    }
    for (const Rung& r : s_.ladder().rungs()) {
        const SizeCenti ours = s_.inventory().position(r.market).yes_centi;
        const auto it = theirs.find(r.market);
        const SizeCenti exch = it == theirs.end() ? 0 : it->second;
        if (ours != exch) {
            log_line({{"t", now + offset_},
                      {"kind", "reconcile"},
                      {"ok", false},
                      {"market", r.market},
                      {"ours_centi", ours},
                      {"exchange_centi", exch}});
            kill(now, "positions do not reconcile on " + r.market);
            return;
        }
    }
    reconciled_ = true;
    log_line({{"t", now + offset_}, {"kind", "reconcile"}, {"ok", true}});
    execute(s_.resume(now + offset_), now);
}

void LiveLoop::handle(const io::LiveEvent& e, TimeMs now) {
    std::visit(
        Overload{
            [&](const MarketEvent& m) {
                if (!std::holds_alternative<BookStale>(m) &&
                    !std::holds_alternative<BookSnapshot>(m)) {
                    offset_ = ts_of(m) - now;
                }
                execute(s_.on_market(m), now);
                if (const auto* t = std::get_if<Trade>(&m); t && sim_) {
                    for (const ExecReport& r : sim_->on_trade(*t)) {
                        exec(r, now);
                    }
                }
            },
            [&](const io::WsFill& f) {
                if (sim_ || !s_.ladder().index_of(f.market)) {
                    return;  // dry run fills are simulated; other markets are not ours
                }
                std::string client = f.client_order_id;
                if (client.empty()) {
                    if (auto it = client_ids_.find(f.order_id); it != client_ids_.end()) {
                        client = it->second;
                    }
                }
                ExecReport r = exec_report(ExecKind::kFill, client, f.market, f.ts);
                r.side = f.side;
                r.price = f.yes_price;
                r.size_centi = f.count;
                r.maker = !f.is_taker;
                r.fee = f.fee;  // the inventory books Kalshi's fee, not ours
                if (f.count > 0 && valid_price(f.yes_price)) {
                    // Our fee model against Kalshi's, on every real fill
                    // (open-questions Q2, Q3).
                    const Money expected = r.maker ? maker_fee(cfg_.fees, f.count, f.yes_price)
                                                   : taker_fee(cfg_.fees, f.count, f.yes_price);
                    log_line({{"t", now + offset_},
                              {"kind", "fee_check"},
                              {"trade_id", f.trade_id},
                              {"market", f.market},
                              {"maker", r.maker},
                              {"price", f.yes_price},
                              {"size_centi", f.count},
                              {"fee_e4", f.fee},
                              {"expected_e4", expected},
                              {"ok", expected == f.fee}});
                }
                exec(r, now);
            },
            [&](const io::WsUserOrder& u) {
                if (sim_) {
                    return;
                }
                learn(u.client_order_id, u.order_id);
                bool known = false;
                for (const auto& o : s_.orders().orders()) {
                    known = known || o.client_id == u.client_order_id;
                }
                if (u.status == "canceled" && known) {
                    exec(exec_report(ExecKind::kCancelAck, u.client_order_id, u.market,
                                     now + offset_),
                         now);
                } else if (u.status == "resting" && !known &&
                           u.client_order_id.rfind(cfg_.order_prefix + "-", 0) == 0) {
                    // Ours, but not in the order manager: its create timed
                    // out, or it was rejected locally after all. Cancel it.
                    log_line({{"t", now + offset_},
                              {"kind", "orphan"},
                              {"client_id", u.client_order_id},
                              {"market", u.market}});
                    send_(io::SendCancel{u.client_order_id, u.order_id, u.market});
                }
            },
            [&](const io::FeedStatus& f) {
                log_line({{"t", now + offset_},
                          {"kind", "feed"},
                          {"feed", f.feed},
                          {"up", f.up},
                          {"reason", f.reason},
                          {"drops", f.drops}});
                if (f.feed != "user" || sim_) {
                    return;
                }
                user_up_ = f.up;
                if (!f.up) {
                    reconciled_ = false;
                    execute(s_.halt(now + offset_, "user feed down: " + f.reason), now);
                } else {
                    reconcile(now);
                }
            },
            [&](const io::SenderReport& r) {
                if (r.report.kind == ExecKind::kAck) {
                    learn(r.report.client_id, r.order_id);
                } else if (r.report.kind == ExecKind::kReject) {
                    deferred_.erase(r.report.client_id);
                }
                exec(r.report, now);
            },
            [&](const io::SenderFatal& f) {
                log_line({{"t", now + offset_}, {"kind", "sender_fatal"}, {"reason", f.reason}});
                kill(now, "sender: " + f.reason);
            },
        },
        e);
}

void LiveLoop::tick(TimeMs now) {
    if (kill_requested_ && !s_.killed()) {
        kill(now, "signal");
    }
    if (!cfg_.kill_file.empty() && !s_.killed() && std::filesystem::exists(cfg_.kill_file)) {
        kill(now, "kill file " + cfg_.kill_file);
    }
    if (cfg_.close_ms > 0 && now + offset_ >= cfg_.close_ms && !s_.killed()) {
        kill(now, "market closed");
    }
    execute(s_.on_time(now + offset_), now);
    if (sim_) {
        for (const ExecReport& r : sim_->advance(now + offset_)) {
            exec(r, now);
        }
    } else if (user_up_ && !reconciled_ && !s_.killed() &&
               now - last_reconcile_ >= cfg_.reconcile_retry_ms) {
        reconcile(now);
    }
}

bool LiveLoop::finished(TimeMs now) const {
    return s_.killed() && (s_.orders().orders().empty() || now - killed_at_ >= cfg_.cancel_wait_ms);
}

}  // namespace mm::app
