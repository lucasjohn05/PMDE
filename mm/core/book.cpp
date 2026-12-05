#include "core/book.h"

namespace mm {
namespace {

bool fill_levels(std::map<Price, SizeCenti, std::greater<>>& out, const std::vector<Level>& in) {
    out.clear();
    for (const Level& l : in) {
        if (!valid_price(l.price) || l.size < 0) {
            return false;
        }
        if (l.size > 0) {
            out[l.price] += l.size;
        }
    }
    return true;
}

}  // namespace

void OrderBook::apply(const BookSnapshot& s) {
    trusted_ = fill_levels(yes_, s.yes) && fill_levels(no_, s.no);
}

bool OrderBook::apply(const BookDelta& d) {
    if (!trusted_) {
        return false;
    }
    if (!valid_price(d.price)) {
        trusted_ = false;
        return false;
    }
    Levels& side = d.side == BookSide::kYes ? yes_ : no_;
    auto it = side.find(d.price);
    const SizeCenti now = (it == side.end() ? 0 : it->second) + d.delta;
    if (now < 0) {
        trusted_ = false;
        return false;
    }
    if (now == 0) {
        if (it != side.end()) {
            side.erase(it);
        }
    } else {
        side[d.price] = now;
    }
    return true;
}

std::optional<Quote> OrderBook::best_bid() const {
    if (yes_.empty()) {
        return std::nullopt;
    }
    return Quote{yes_.begin()->first, yes_.begin()->second};
}

std::optional<Quote> OrderBook::best_ask() const {
    if (no_.empty()) {
        return std::nullopt;
    }
    return Quote{complement(no_.begin()->first), no_.begin()->second};
}

std::vector<Quote> OrderBook::bids() const {
    std::vector<Quote> out;
    out.reserve(yes_.size());
    for (const auto& [price, size] : yes_) {
        out.push_back({price, size});
    }
    return out;
}

std::vector<Quote> OrderBook::asks() const {
    std::vector<Quote> out;
    out.reserve(no_.size());
    for (const auto& [price, size] : no_) {
        out.push_back({complement(price), size});
    }
    return out;
}

SizeCenti OrderBook::bid_size_at(Price price) const {
    auto it = yes_.find(price);
    return it == yes_.end() ? 0 : it->second;
}

SizeCenti OrderBook::ask_size_at(Price price) const {
    auto it = no_.find(complement(price));
    return it == no_.end() ? 0 : it->second;
}

}  // namespace mm
