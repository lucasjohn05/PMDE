#include "core/ladder.h"

#include <algorithm>
#include <type_traits>

namespace mm {

bool Ladder::add_rung(std::string market, StrikeE4 strike) {
    for (const Rung& r : rungs_) {
        if (r.market == market || r.strike == strike) {
            return false;
        }
    }
    auto pos = std::lower_bound(rungs_.begin(), rungs_.end(), strike,
                                [](const Rung& r, StrikeE4 k) { return r.strike < k; });
    rungs_.insert(pos, Rung{std::move(market), strike, OrderBook{}});
    return true;
}

std::optional<std::size_t> Ladder::index_of(const std::string& market) const {
    for (std::size_t i = 0; i < rungs_.size(); ++i) {
        if (rungs_[i].market == market) {
            return i;
        }
    }
    return std::nullopt;
}

bool Ladder::apply(const MarketEvent& e) {
    auto i = index_of(market_of(e));
    if (!i) {
        return false;
    }
    OrderBook& book = rungs_[*i].book;
    return std::visit(
        [&book](const auto& ev) {
            using T = std::decay_t<decltype(ev)>;
            if constexpr (std::is_same_v<T, BookSnapshot>) {
                book.apply(ev);
                return book.trusted();
            } else if constexpr (std::is_same_v<T, BookDelta>) {
                return book.apply(ev);
            } else if constexpr (std::is_same_v<T, BookStale>) {
                book.mark_stale();
                return true;
            } else {
                return false;  // a trade changes no book
            }
        },
        e);
}

std::vector<StrikeE4> Ladder::strikes() const {
    std::vector<StrikeE4> out;
    out.reserve(rungs_.size());
    for (const Rung& r : rungs_) {
        out.push_back(r.strike);
    }
    return out;
}

}  // namespace mm
