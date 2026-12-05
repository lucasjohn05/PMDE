#pragma once

#include <string>
#include <variant>
#include <vector>

#include "core/types.h"

namespace mm {

// Everything core reacts to is one of these events, in the order the I/O
// layer (live websocket or replay reader) delivers them. core keeps no
// clock: an event's ts is Kalshi's, and is the only notion of time core has.

// Which of Kalshi's two bid books a level belongs to. Kalshi publishes YES
// bids and NO bids; a NO bid at p is a YES ask at 10000 - p.
enum class BookSide { kYes, kNo };

struct Level {
    Price price;     // bps, on the level's own side
    SizeCenti size;  // hundredths of a contract, > 0
};

// The whole book of one market. A snapshot makes a stale book trusted.
struct BookSnapshot {
    std::string market;
    TimeMs ts = 0;
    std::vector<Level> yes;  // YES bids
    std::vector<Level> no;   // NO bids
};

// One level's signed size change.
struct BookDelta {
    std::string market;
    TimeMs ts = 0;
    BookSide side = BookSide::kYes;
    Price price = 0;  // on `side`
    SizeCenti delta = 0;
};

// The book can no longer be trusted (a dropped message, a sequence gap, a
// lost connection) until the next snapshot.
struct BookStale {
    std::string market;
    TimeMs ts = 0;
    std::string reason;
};

// Which side of the YES book the taker was on: kBuyYes lifted resting YES
// asks; kSellYes hit resting YES bids. (Kalshi's taker_book_side bid/ask.)
enum class TakerSide { kBuyYes, kSellYes };

// A trade printed on the exchange (anyone's).
struct Trade {
    std::string market;
    TimeMs ts = 0;
    Price yes_price = 0;
    SizeCenti count = 0;
    TakerSide taker = TakerSide::kBuyYes;
};

using MarketEvent = std::variant<BookSnapshot, BookDelta, BookStale, Trade>;

const std::string& market_of(const MarketEvent& e);
TimeMs ts_of(const MarketEvent& e);

}  // namespace mm
