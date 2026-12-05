#include "core/strategy.h"

#include <cstdlib>
#include <stdexcept>
#include <type_traits>

namespace mm {

void Output::append(Output&& o) {
    actions.insert(actions.end(), std::make_move_iterator(o.actions.begin()),
                   std::make_move_iterator(o.actions.end()));
    logs.insert(logs.end(), std::make_move_iterator(o.logs.begin()),
                std::make_move_iterator(o.logs.end()));
}

Strategy::Strategy(StrategyConfig cfg) : cfg_(std::move(cfg)), orders_(cfg_.order_prefix) {
    if (!cfg_.fees.is_set()) {
        throw std::invalid_argument("strategy: no fee schedule (it comes from the series API)");
    }
}

Output Strategy::add_rung(TimeMs ts, const std::string& market, StrikeE4 strike) {
    Output out;
    if (ladder_.add_rung(market, strike)) {
        reprice(ts, out);
    }
    return out;
}

Output Strategy::on_params(TimeMs ts, const ModelParams& p) {
    Output out;
    if (auto err = validate(p)) {
        out.append(kill(ts, "bad model params: " + *err));
        return out;
    }
    params_ = p;
    reprice(ts, out);
    out.append(requote(ts));
    return out;
}

void Strategy::reprice(TimeMs ts, Output& out) {
    fairs_.clear();
    if (!params_) {
        return;
    }
    fairs_ = price_ladder(*params_, ladder_.strikes());
    // Every rung, quotable or not, with what the isotonic fit moved and why
    // a rung is not quoted: the log of both rules.
    FairLog log{ts, params_->event, {}, fairs_, {}};
    for (std::size_t i = 0; i < fairs_.size(); ++i) {
        log.markets.push_back(ladder_.rungs()[i].market);
        log.half_spreads.push_back(half_spread(fairs_[i], cfg_.quoter));
    }
    out.logs.push_back(std::move(log));
}

Output Strategy::on_market(const MarketEvent& e) {
    const TimeMs ts = ts_of(e);
    Output out = on_time(ts);
    if (std::holds_alternative<Trade>(e)) {
        return out;  // trades move no book; the fill simulator reads them
    }
    const auto i = ladder_.index_of(market_of(e));
    if (!i) {
        return out;
    }
    ladder_.apply(e);
    log_top(ts, *i, out);
    for (auto& ep : violations_.update(ts, find_violations(ladder_, cfg_.fees))) {
        out.logs.push_back(ViolationLog{std::move(ep)});
    }
    out.append(requote(ts));
    return out;
}

Output Strategy::on_exec(const ExecReport& r) {
    Output out;
    last_ts_ = std::max(last_ts_, r.ts);
    orders_.on_exec(r);
    if (r.kind == ExecKind::kFill) {
        // Applied whether or not the order is still known: a fill can
        // arrive after we asked to cancel, and it is ours either way.
        inventory_.apply_fill(r.market, r.side, r.price, r.size_centi, r.fee);
    }
    out.logs.push_back(ExecLog{r, inventory_.position(r.market).yes_centi});
    out.append(requote(r.ts));
    return out;
}

Output Strategy::on_time(TimeMs ts) {
    Output out;
    last_ts_ = std::max(last_ts_, ts);
    if (!stopped_ && cfg_.stop_quoting_at && ts >= *cfg_.stop_quoting_at) {
        stopped_ = true;
        out.append(requote(ts));
    }
    return out;
}

Output Strategy::kill(TimeMs ts, const std::string& reason) {
    Output out;
    if (!killed_) {
        killed_ = true;
        out.logs.push_back(KillLog{ts, reason});
    }
    for (auto& c : orders_.cancel_all()) {
        out.logs.push_back(CancelLog{ts, c});
        out.actions.push_back(std::move(c));
    }
    return out;
}

Output Strategy::halt(TimeMs ts, const std::string& reason) {
    Output out;
    if (halted_) {
        return out;
    }
    halted_ = true;
    out.logs.push_back(HaltLog{ts, true, reason});
    out.append(requote(ts));
    return out;
}

Output Strategy::resume(TimeMs ts) {
    Output out;
    if (!halted_) {
        return out;
    }
    halted_ = false;
    out.logs.push_back(HaltLog{ts, false, ""});
    out.append(requote(ts));
    return out;
}

Output Strategy::settle(TimeMs ts, const std::string& market, bool yes) {
    Output out;
    const SizeCenti pos = inventory_.position(market).yes_centi;
    inventory_.settle(market, yes);
    out.logs.push_back(SettleLog{ts, market, yes, pos});
    return out;
}

Money Strategy::pnl() const {
    return inventory_.pnl([this](const std::string& market, SizeCenti yes) -> std::optional<Price> {
        const auto i = ladder_.index_of(market);
        if (!i || !ladder_.rungs()[*i].book.trusted()) {
            return std::nullopt;
        }
        const OrderBook& b = ladder_.rungs()[*i].book;
        const auto q = yes > 0 ? b.best_bid() : b.best_ask();
        return q ? std::optional<Price>(q->price) : std::nullopt;
    });
}

RiskView Strategy::risk_view(const std::string& market, Side side) const {
    RiskView v;
    v.killed = killed_;
    const auto i = ladder_.index_of(market);
    v.book_trusted = i && ladder_.rungs()[*i].book.trusted();
    v.position_centi = inventory_.position(market).yes_centi;
    v.open_same_side_centi = orders_.open_centi(market, side);
    v.ladder_net_centi = inventory_.ladder_net_centi();
    v.open_side_total_centi = orders_.open_centi(side);
    v.gross_centi = orders_.open_centi(Side::kBuy) + orders_.open_centi(Side::kSell);
    for (const auto& [m, p] : inventory_.positions()) {
        v.gross_centi += std::abs(p.yes_centi);
    }
    v.pnl = pnl();
    return v;
}

FairInputs Strategy::fair_inputs(std::size_t rung) const {
    FairInputs in{cfg_.fair_mode, cfg_.mid_weight, fairs_[rung].fair, std::nullopt};
    const Rung& r = ladder_.rungs()[rung];
    if (cfg_.fair_mode != FairMode::kMidAnchored || !fairs_[rung].quotable() || !r.book.trusted()) {
        return in;
    }
    std::vector<Quote> own_bids, own_asks;
    if (cfg_.book_has_own_orders) {
        // Orders the exchange has acknowledged rest in its book; one not
        // yet acknowledged may not, and is left in.
        for (const WorkingOrder& o : orders_.orders()) {
            if (o.market == r.market && o.state != WorkingOrder::State::kPendingNew &&
                o.remaining_centi > 0) {
                (o.side == Side::kBuy ? own_bids : own_asks)
                    .push_back({o.price, o.remaining_centi});
            }
        }
    }
    in.mid = others_mid(r.book, own_bids, own_asks);
    return in;
}

void Strategy::place(TimeMs ts, std::size_t rung, Side side, Price price, Contracts size,
                     Output& out) {
    const std::string& market = ladder_.rungs()[rung].market;
    // Checked before an id is taken: a rejected order leaves no trace in
    // the order manager.
    const PlaceOrder probe{"", market, side, price, size};
    if (auto reject = check_order(probe, risk_view(market, side), cfg_.risk)) {
        const auto key = std::make_pair(market, side);
        auto it = last_reject_.find(key);
        if (it == last_reject_.end() || it->second != *reject) {
            out.logs.push_back(RiskRejectLog{ts, probe, *reject});
            last_reject_[key] = *reject;
        }
        return;
    }
    last_reject_.erase(std::make_pair(market, side));
    PlaceOrder o = orders_.place(market, side, price, size);
    out.logs.push_back(PlaceLog{ts, o});
    out.actions.push_back(std::move(o));
}

void Strategy::log_top(TimeMs ts, std::size_t rung, Output& out) {
    const Rung& r = ladder_.rungs()[rung];
    const auto bid = r.book.best_bid();
    const auto ask = r.book.best_ask();
    TopLog t{ts,
             r.market,
             bid ? std::optional<Price>(bid->price) : std::nullopt,
             ask ? std::optional<Price>(ask->price) : std::nullopt,
             bid ? bid->size : 0,
             ask ? ask->size : 0,
             r.book.trusted()};
    auto it = last_top_.find(r.market);
    if (it != last_top_.end() && it->second.bid == t.bid && it->second.ask == t.ask &&
        it->second.bid_size == t.bid_size && it->second.ask_size == t.ask_size &&
        it->second.trusted == t.trusted) {
        return;
    }
    last_top_[r.market] = t;
    out.logs.push_back(std::move(t));
}

Output Strategy::requote(TimeMs ts) {
    Output out;
    if (!killed_ && loss_cap_hit(pnl(), cfg_.risk)) {
        return kill(ts, "daily loss cap");
    }
    const auto& rungs = ladder_.rungs();
    const bool quoting =
        params_ && !killed_ && !halted_ && !stopped_ && fairs_.size() == rungs.size();
    std::vector<TargetQuote> targets(rungs.size());
    std::vector<FairInputs> inputs(rungs.size());
    if (quoting) {
        std::vector<SizeCenti> positions;
        positions.reserve(rungs.size());
        for (const Rung& r : rungs) {
            positions.push_back(inventory_.position(r.market).yes_centi);
        }
        std::vector<StrikeFair> quoted = fairs_;
        for (std::size_t i = 0; i < rungs.size(); ++i) {
            inputs[i] = fair_inputs(i);
            if (inputs[i].mid) {
                quoted[i].fair = anchored_fair(*inputs[i].mid, fairs_[i].fair, cfg_.mid_weight);
            }
        }
        targets =
            make_quotes(ladder_, quoted, positions, inventory_.ladder_net_centi(), cfg_.quoter);
        for (std::size_t i = 0; i < rungs.size(); ++i) {
            if (!rungs[i].book.trusted() || !fairs_[i].quotable()) {
                continue;  // not quoted anyway; the skip state waits for a book
            }
            if (cfg_.fair_mode == FairMode::kMidAnchored && !inputs[i].mid) {
                targets[i].bid.reset();  // nothing to anchor to: one side has only us, or no one
                targets[i].ask.reset();
            }
            const Price fair = fairs_[i].fair;
            const MarketGap g = market_gap(rungs[i].book, fair);
            const bool skip = g.gap > cfg_.max_fair_market_gap;
            const bool was = skipping_.count(rungs[i].market) > 0;
            if (skip != was) {
                out.logs.push_back(SkipLog{ts, rungs[i].market, rungs[i].strike, skip, fair, g,
                                           cfg_.max_fair_market_gap});
                if (skip) {
                    skipping_.insert(rungs[i].market);
                } else {
                    skipping_.erase(rungs[i].market);
                }
            }
            if (skip) {
                targets[i].bid.reset();
                targets[i].ask.reset();
            }
        }
    }
    for (std::size_t i = 0; i < rungs.size(); ++i) {
        const std::string& market = rungs[i].market;
        const TargetQuote& t = targets[i];
        auto last = last_target_.find(market);
        if (quoting && (last == last_target_.end() || last->second.bid != t.bid ||
                        last->second.ask != t.ask)) {
            out.logs.push_back(QuoteLog{ts, market, t, inputs[i]});
            last_target_[market] = t;
        }
        for (Side side : {Side::kBuy, Side::kSell}) {
            const std::optional<Price> want = side == Side::kBuy ? t.bid : t.ask;
            const WorkingOrder* have = orders_.active(market, side);
            if (have && (!want || std::abs(have->price - *want) >= cfg_.replace_threshold)) {
                if (auto c = orders_.cancel(have->client_id)) {
                    out.logs.push_back(CancelLog{ts, *c});
                    out.actions.push_back(std::move(*c));
                }
                have = nullptr;
            }
            // One order per side at a time: a replacement waits for the
            // cancel ack, so exposure is never counted twice and never
            // doubled at the exchange.
            if (want && !have && !orders_.cancelling(market, side)) {
                place(ts, i, side, *want, t.size, out);
            }
        }
    }
    return out;
}

}  // namespace mm
