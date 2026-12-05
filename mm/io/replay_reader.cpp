#include "io/replay_reader.h"

#include <algorithm>
#include <nlohmann/json.hpp>

#include "core/strike.h"
#include "io/rfc3339.h"

namespace mm::io {
namespace {

using nlohmann::json;

const json& field(const json& j, const char* name) {
    auto it = j.find(name);
    if (it == j.end()) {
        throw ParseError(std::string("missing field \"") + name + "\"");
    }
    return *it;
}

std::string str(const json& j, const char* name) {
    const json& v = field(j, name);
    if (!v.is_string()) {
        throw ParseError(std::string("field \"") + name + "\" is not a string");
    }
    return v.get<std::string>();
}

std::int64_t num(const json& j, const char* name) {
    const json& v = field(j, name);
    if (!v.is_number_integer()) {
        throw ParseError(std::string("field \"") + name + "\" is not an integer");
    }
    return v.get<std::int64_t>();
}

Price price_field(const json& j, const char* name) {
    const std::int64_t p = num(j, name);
    if (p < kMinPrice || p > kMaxPrice) {
        throw ParseError(std::string("field \"") + name + "\" is not a price in bps");
    }
    return static_cast<Price>(p);
}

std::vector<Level> levels(const json& j, const char* name) {
    std::vector<Level> out;
    auto it = j.find(name);
    if (it == j.end()) {
        return out;  // PMDE omits an empty side
    }
    if (!it->is_array()) {
        throw ParseError(std::string("field \"") + name + "\" is not an array");
    }
    for (const json& pair : *it) {
        if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number_integer() ||
            !pair[1].is_number_integer()) {
            throw ParseError(std::string("bad level in \"") + name + "\"");
        }
        const auto p = pair[0].get<std::int64_t>();
        if (p < kMinPrice || p > kMaxPrice) {
            throw ParseError("level price out of range");
        }
        out.push_back({static_cast<Price>(p), pair[1].get<SizeCenti>()});
    }
    return out;
}

}  // namespace

SessionRecord parse_session_line(std::string_view line, TimeMs ts_fallback) {
    json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        throw ParseError("not a JSON object");
    }
    SessionRecord r;
    r.rung.market = str(j, "market");
    r.rung.event = j.value("event", "");
    r.rung.strike_type = j.value("strike_type", "");
    r.rung.open_ms = num(j, "open_ms");
    const std::string floor = j.value("floor", "");
    if (auto k = parse_strike_e4(floor)) {
        r.rung.strike = *k;
    } else if (!floor.empty()) {
        throw ParseError("floor \"" + floor + "\" is not a strike");
    }
    r.seq = j.value("seq", std::int64_t{0});
    r.recv_ms = num(j, "recv_ms");
    r.venue_ts = j.contains("ts_ms");
    const TimeMs ts = r.venue_ts ? num(j, "ts_ms") : ts_fallback;

    const std::string type = str(j, "type");
    const std::string stale = j.value("stale", "");
    if (!stale.empty() || type == "stale") {
        r.event = BookStale{r.rung.market, ts, stale.empty() ? "stale" : stale};
    } else if (type == "snapshot") {
        r.event = BookSnapshot{r.rung.market, ts, levels(j, "yes"), levels(j, "no")};
    } else if (type == "delta") {
        const std::string side = str(j, "side");
        if (side != "yes" && side != "no") {
            throw ParseError("delta side \"" + side + "\"");
        }
        r.event = BookDelta{r.rung.market, ts, side == "yes" ? BookSide::kYes : BookSide::kNo,
                            price_field(j, "price"), num(j, "delta")};
    } else {
        throw ParseError("unknown type \"" + type + "\"");
    }
    return r;
}

std::optional<SessionRecord> SessionReader::next() {
    while (std::getline(in_, buf_)) {
        ++line_;
        if (buf_.find_first_not_of(" \t\r") == std::string::npos) {
            continue;
        }
        try {
            // A line without ts_ms is timed at its recv_ms moved onto
            // Kalshi's clock by the last offset seen.
            SessionRecord r = parse_session_line(buf_, 0);
            if (r.venue_ts) {
                skew_ = ts_of(r.event) - r.recv_ms;
            } else {
                const TimeMs ts = r.recv_ms + skew_.value_or(0);
                std::visit([ts](auto& ev) { ev.ts = ts; }, r.event);
            }
            return r;
        } catch (const ParseError& e) {
            throw ParseError("line " + std::to_string(line_) + ": " + e.what());
        }
    }
    return std::nullopt;
}

Trade parse_trade_line(std::string_view line) {
    json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        throw ParseError("not a JSON object");
    }
    Trade t;
    t.market = str(j, "ticker");
    const auto ts = parse_rfc3339_ms(str(j, "created_time"));
    const auto price = parse_price_dollars(str(j, "yes_price_dollars"));
    const auto count = parse_count_centi(str(j, "count_fp"));
    if (!ts || !price || !count || *count <= 0) {
        throw ParseError("bad created_time, yes_price_dollars or count_fp");
    }
    t.ts = *ts;
    t.yes_price = *price;
    t.count = *count;
    // taker_book_side is the taker's side of the YES book (docs/contract.md).
    const std::string side = str(j, "taker_book_side");
    if (side == "bid") {
        t.taker = TakerSide::kBuyYes;
    } else if (side == "ask") {
        t.taker = TakerSide::kSellYes;
    } else {
        throw ParseError("taker_book_side \"" + side + "\"");
    }
    return t;
}

std::vector<Trade> read_trades(std::istream& in) {
    std::vector<Trade> out;
    std::string line;
    std::size_t n = 0;
    while (std::getline(in, line)) {
        ++n;
        if (line.find_first_not_of(" \t\r") == std::string::npos) {
            continue;
        }
        try {
            out.push_back(parse_trade_line(line));
        } catch (const ParseError& e) {
            throw ParseError("trades line " + std::to_string(n) + ": " + e.what());
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const Trade& a, const Trade& b) { return a.ts < b.ts; });
    return out;
}

}  // namespace mm::io

namespace mm::io {

std::optional<ReplayItem> ReplaySource::next() {
    if (!pending_ && !session_done_) {
        pending_ = session_.next();
        session_done_ = !pending_;
    }
    const bool have_trade = next_trade_ < trades_.size();
    if (have_trade && (!pending_ || trades_[next_trade_].ts < ts_of(pending_->event))) {
        return ReplayItem{trades_[next_trade_++], std::nullopt};
    }
    if (!pending_) {
        return std::nullopt;
    }
    ReplayItem item{std::move(pending_->event), std::move(pending_->rung)};
    pending_.reset();
    return item;
}

}  // namespace mm::io
