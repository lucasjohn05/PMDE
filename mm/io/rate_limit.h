#pragma once

// A token bucket for Kalshi's write rate limit. Kalshi's docs: each write
// costs tokens (an order 10, a cancel 2), refilled at the account tier's
// budget per second (Basic: 100). The bucket starts full and holds at most
// one second of budget.

#include <algorithm>
#include <cstdint>

#include "core/types.h"

namespace mm::io {

class TokenBucket {
  public:
    TokenBucket(std::int64_t per_second, TimeMs now)
        : rate_(per_second), tokens_milli_(per_second * 1000), last_(now) {}

    // Takes `cost` tokens if they are there.
    bool try_take(std::int64_t cost, TimeMs now) {
        refill(now);
        if (tokens_milli_ < cost * 1000) {
            return false;
        }
        tokens_milli_ -= cost * 1000;
        return true;
    }

    // How long until `cost` tokens are there (0 if they are now).
    TimeMs wait_ms(std::int64_t cost, TimeMs now) {
        refill(now);
        const std::int64_t missing = cost * 1000 - tokens_milli_;
        return missing <= 0 ? 0 : (missing + rate_ - 1) / rate_;
    }

  private:
    void refill(TimeMs now) {
        if (now > last_) {
            // rate_ tokens per second is rate_ milli-tokens per ms.
            tokens_milli_ = std::min(rate_ * 1000, tokens_milli_ + (now - last_) * rate_);
            last_ = now;
        }
    }

    std::int64_t rate_;
    std::int64_t tokens_milli_;
    TimeMs last_;
};

}  // namespace mm::io
