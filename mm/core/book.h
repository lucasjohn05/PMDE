#pragma once

#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "core/events.h"
#include "core/types.h"

namespace mm {

// The best price on one side of the YES book and the size resting there.
struct Quote {
    Price price;
    SizeCenti size;
    friend bool operator==(const Quote&, const Quote&) = default;
};

// One market's order book, rebuilt from a snapshot and the deltas after it.
//
// Kalshi publishes two bid books, YES bids and NO bids; a NO bid at p is a
// YES ask at 10000 - p. The book keeps them as published and converts when
// asked for asks.
//
// A book is trusted only from a snapshot on. A stale event, or a delta that
// cannot be applied (a level going negative, a price out of range), makes
// it untrusted until the next snapshot, and deltas before then are
// ignored: a book is never used with a missing delta (CLAUDE.md).
class OrderBook {
  public:
    void apply(const BookSnapshot& s);

    // Applies d. Returns false, and leaves the book untrusted, if the book
    // was already untrusted or d cannot be applied.
    bool apply(const BookDelta& d);

    void mark_stale() { trusted_ = false; }
    bool trusted() const { return trusted_; }

    // The best YES bid and ask; nullopt if that side is empty. Answered
    // whether or not the book is trusted: callers check trusted().
    std::optional<Quote> best_bid() const;
    std::optional<Quote> best_ask() const;

    // Every level, best first: YES bids by descending price, YES asks by
    // ascending price.
    std::vector<Quote> bids() const;
    std::vector<Quote> asks() const;

    // Size resting at exactly `price` on a side of the YES book.
    SizeCenti bid_size_at(Price price) const;
    SizeCenti ask_size_at(Price price) const;

  private:
    // price -> size, both as published (each on its own side).
    using Levels = std::map<Price, SizeCenti, std::greater<>>;
    Levels yes_;
    Levels no_;
    bool trusted_ = false;
};

}  // namespace mm
