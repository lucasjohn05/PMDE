#include "core/events.h"

namespace mm {

const std::string& market_of(const MarketEvent& e) {
    return std::visit([](const auto& ev) -> const std::string& { return ev.market; }, e);
}

TimeMs ts_of(const MarketEvent& e) {
    return std::visit([](const auto& ev) { return ev.ts; }, e);
}

}  // namespace mm
