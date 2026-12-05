#include "core/ladder_model.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace mm {
namespace {

// Regularized incomplete beta I_x(a, b) by Lentz's continued fraction
// (Numerical Recipes 6.4), used for the Student-t CDF. Converges in a few
// dozen terms for the arguments the t CDF produces.
double incomplete_beta_cf(double a, double b, double x) {
    constexpr int kMaxIter = 300;
    constexpr double kEps = 1e-15;
    constexpr double kTiny = 1e-300;
    const double qab = a + b;
    const double qap = a + 1.0;
    const double qam = a - 1.0;
    double c = 1.0;
    double d = 1.0 - qab * x / qap;
    if (std::fabs(d) < kTiny) {
        d = kTiny;
    }
    d = 1.0 / d;
    double h = d;
    for (int m = 1; m <= kMaxIter; ++m) {
        const double m2 = 2.0 * m;
        double aa = m * (b - m) * x / ((qam + m2) * (a + m2));
        d = 1.0 + aa * d;
        if (std::fabs(d) < kTiny) {
            d = kTiny;
        }
        c = 1.0 + aa / c;
        if (std::fabs(c) < kTiny) {
            c = kTiny;
        }
        d = 1.0 / d;
        h *= d * c;
        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2));
        d = 1.0 + aa * d;
        if (std::fabs(d) < kTiny) {
            d = kTiny;
        }
        c = 1.0 + aa / c;
        if (std::fabs(c) < kTiny) {
            c = kTiny;
        }
        d = 1.0 / d;
        const double del = d * c;
        h *= del;
        if (std::fabs(del - 1.0) < kEps) {
            break;
        }
    }
    return h;
}

double regularized_incomplete_beta(double a, double b, double x) {
    if (x <= 0.0) {
        return 0.0;
    }
    if (x >= 1.0) {
        return 1.0;
    }
    const double log_front =
        std::lgamma(a + b) - std::lgamma(a) - std::lgamma(b) + a * std::log(x) + b * std::log1p(-x);
    const double front = std::exp(log_front);
    // The continued fraction converges fast for x < (a+1)/(a+b+2); use the
    // symmetry I_x(a,b) = 1 - I_{1-x}(b,a) on the other side.
    if (x < (a + 1.0) / (a + b + 2.0)) {
        return front * incomplete_beta_cf(a, b, x) / a;
    }
    return 1.0 - front * incomplete_beta_cf(b, a, 1.0 - x) / b;
}

}  // namespace

double normal_cdf(double x) { return 0.5 * std::erfc(-x / std::sqrt(2.0)); }

double student_t_cdf(double t, double df) {
    // P(T <= t) = 1 - I_{df/(df+t^2)}(df/2, 1/2) / 2 for t >= 0; symmetric.
    const double x = df / (df + t * t);
    const double tail = 0.5 * regularized_incomplete_beta(df / 2.0, 0.5, x);
    return t >= 0 ? 1.0 - tail : tail;
}

std::optional<std::string> validate(const ModelParams& p) {
    if (!std::isfinite(p.mean) || p.mean <= 0) {
        return "mean must be a positive, finite price in dollars";
    }
    if (!std::isfinite(p.sigma) || p.sigma <= 0) {
        return "sigma must be positive and finite";
    }
    if (p.df && (!std::isfinite(*p.df) || *p.df < 1.0)) {
        return "df must be at least 1";
    }
    if (!std::isfinite(p.mean_se) || p.mean_se < 0) {
        return "mean_se must be non-negative and finite";
    }
    return std::nullopt;
}

std::optional<std::string> params_stale(const ModelParams& p, TimeMs session_open, TimeMs now) {
    constexpr TimeMs kDayMs = 24LL * 3600 * 1000;
    const TimeMs day_start = session_open - ((session_open % kDayMs) + kDayMs) % kDayMs;
    if (p.as_of < day_start) {
        return "made before the session's opening day (UTC)";
    }
    if (p.as_of > now) {
        return "as_of is in the future";
    }
    return std::nullopt;
}

double prob_above(const ModelParams& p, StrikeE4 strike) {
    // AAA reports V to four decimals, and a rung pays on V > K strictly
    // (docs/contract.md). With V the continuous forecast X rounded to the
    // nearest $0.0001, V > K exactly when V >= K + 0.0001, that is when
    // X >= K + 0.00005: the strike moves up by half a grid step. On a
    // value landing exactly on a strike (it happens: strikes are $0.005
    // apart) the rung settles No, and this puts that mass on No too.
    const double k = static_cast<double>(strike) / 1e4 + 0.00005;
    const double z = (k - p.mean) / p.sigma;
    const double cdf = p.df ? student_t_cdf(z, *p.df) : normal_cdf(z);
    return std::clamp(1.0 - cdf, 0.0, 1.0);
}

std::vector<StrikeFair> price_ladder(const ModelParams& p, std::span<const StrikeE4> strikes) {
    if (auto err = validate(p)) {
        throw std::invalid_argument("price_ladder: " + *err);
    }
    if (!std::is_sorted(strikes.begin(), strikes.end())) {
        throw std::invalid_argument("price_ladder: strikes must be ascending");
    }
    std::vector<StrikeFair> out;
    out.reserve(strikes.size());
    double prev = 1.0;
    for (StrikeE4 k : strikes) {
        // One CDF makes the sequence monotone already; the running minimum
        // guards it against rounding in the CDF's last bits, so monotone
        // holds by construction, not by luck.
        const double prob = std::min(prev, prob_above(p, k));
        prev = prob;
        const auto fair = static_cast<Price>(std::lround(prob * kMaxPrice));
        out.push_back({k, prob, fair});
    }
    return out;
}

}  // namespace mm
