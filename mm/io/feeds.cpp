#include "io/feeds.h"

namespace mm::io {

MarketFeed::MarketFeed(std::vector<std::string> markets, LiveQueue& queue, Resync resync,
                       TimeMs snapshot_timeout_ms)
    : markets_(std::move(markets)),
      known_(markets_.begin(), markets_.end()),
      queue_(queue),
      resync_(std::move(resync)),
      snapshot_timeout_ms_(snapshot_timeout_ms) {}

void MarketFeed::on_open(TimeMs now) {
    std::lock_guard lock(mu_);
    live_ = true;
    opened_at_ = now;
    synced_.clear();
    last_seq_.clear();
    queue_.push_control(FeedStatus{"market", true, "", drops_, now});
}

void MarketFeed::lose(const std::string& reason, TimeMs now) {
    if (!live_) {
        return;  // already lost this session
    }
    live_ = false;
    queue_.push_control(FeedStatus{"market", false, reason, drops_, now});
    for (const auto& m : markets_) {
        queue_.push_control(MarketEvent{BookStale{m, now, reason}});
    }
    resync_(reason);
}

void MarketFeed::on_text(const std::string& text, TimeMs now) {
    std::lock_guard lock(mu_);
    if (!live_) {
        return;  // the rest of a lost session
    }
    WsMessage m;
    try {
        m = parse_ws_message(text, now);
    } catch (const WsParseError&) {
        lose("invalid_message", now);
        return;
    }
    if (m.type == "error") {
        lose("venue_error " + m.error, now);
        return;
    }
    const bool book =
        std::holds_alternative<BookSnapshot>(m.body) || std::holds_alternative<BookDelta>(m.body);
    if (!book && !std::holds_alternative<Trade>(m.body)) {
        return;  // subscribed acks and the like
    }
    if (book) {
        // One seq per subscription, across all its markets.
        if (!m.seq) {
            lose("invalid_message", now);
            return;
        }
        auto it = last_seq_.find(m.sid);
        if (it != last_seq_.end() && *m.seq != it->second + 1) {
            lose("seq_gap", now);
            return;
        }
        last_seq_[m.sid] = *m.seq;
    }
    MarketEvent e;
    if (auto* s = std::get_if<BookSnapshot>(&m.body)) {
        if (!known_.count(s->market)) {
            return;
        }
        synced_.insert(s->market);
        e = std::move(*s);
    } else if (auto* d = std::get_if<BookDelta>(&m.body)) {
        if (!known_.count(d->market)) {
            return;
        }
        e = std::move(*d);
    } else {
        e = std::get<Trade>(std::move(m.body));
    }
    if (!queue_.try_push(std::move(e))) {
        ++drops_;
        lose("dropped", now);
    }
}

void MarketFeed::on_lost(const std::string& reason, TimeMs now) {
    std::lock_guard lock(mu_);
    if (live_) {
        lose(reason, now);
    } else {
        queue_.push_control(FeedStatus{"market", false, reason, drops_, now});
    }
}

void MarketFeed::on_tick(TimeMs now) {
    std::lock_guard lock(mu_);
    if (live_ && synced_.size() < known_.size() && now - opened_at_ > snapshot_timeout_ms_) {
        lose("snapshot_timeout", now);
    }
}

std::uint64_t MarketFeed::drops() const {
    std::lock_guard lock(mu_);
    return drops_;
}

UserFeed::UserFeed(LiveQueue& queue, Resync resync) : queue_(queue), resync_(std::move(resync)) {}

void UserFeed::on_open(TimeMs now) {
    std::lock_guard lock(mu_);
    live_ = true;
    queue_.push_control(FeedStatus{"user", true, "", 0, now});
}

void UserFeed::on_text(const std::string& text, TimeMs now) {
    std::lock_guard lock(mu_);
    if (!live_) {
        return;
    }
    WsMessage m;
    try {
        m = parse_ws_message(text, now);
    } catch (const WsParseError& e) {
        // A fill we cannot read is a fill we would miss: the feed is lost.
        live_ = false;
        queue_.push_control(
            FeedStatus{"user", false, std::string("invalid_message ") + e.what(), 0, now});
        resync_("invalid_message");
        return;
    }
    if (m.type == "error") {
        live_ = false;
        queue_.push_control(FeedStatus{"user", false, "venue_error " + m.error, 0, now});
        resync_("venue_error");
        return;
    }
    if (auto* f = std::get_if<WsFill>(&m.body)) {
        if (seen_trades_.insert(f->trade_id).second) {
            queue_.push_control(std::move(*f));
        }
    } else if (auto* u = std::get_if<WsUserOrder>(&m.body)) {
        queue_.push_control(std::move(*u));
    }
}

void UserFeed::on_lost(const std::string& reason, TimeMs now) {
    std::lock_guard lock(mu_);
    live_ = false;
    queue_.push_control(FeedStatus{"user", false, reason, 0, now});
}

}  // namespace mm::io
