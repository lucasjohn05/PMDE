#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/types.h"

namespace mm {

// The forecast distribution of the settlement value V (AAA's national
// average, dollars), as the model params file gives it
// (docs/model-params.md). This is the only place in ladder-mm where a
// floating-point number stands for anything price-like, and it is a gas
// price in dollars, not a contract price.
struct ModelParams {
    std::string event;         // e.g. KXAAAGASD-26DEC05
    double mean = 0;           // location, dollars
    double sigma = 0;          // scale, dollars (> 0). For a Student-t this is the
                               // scale, not the standard deviation.
    std::optional<double> df;  // degrees of freedom: Student-t if set, else normal
    double mean_se = 0;        // standard error of `mean`, dollars (>= 0); drives quote width
    TimeMs as_of = 0;          // when the forecast was made
};

// Why params cannot be used, or nullopt if they can.
std::optional<std::string> validate(const ModelParams& p);

// Why params are too old (or too new) for the session that opens at
// session_open, or nullopt if they are fresh. Fresh means made on or after
// 00:00 UTC of the session's opening day, and not after `now`. The previous
// day's session opened the day before, so its file fails.
std::optional<std::string> params_stale(const ModelParams& p, TimeMs session_open, TimeMs now);

// P(V > K) for one strike, with V reported on AAA's 4-decimal grid.
double prob_above(const ModelParams& p, StrikeE4 strike);

struct StrikeFair {
    StrikeE4 strike = 0;
    double p_above = 0;  // P(V > strike)
    Price fair = 0;      // p_above in bps, rounded to nearest
};

// Prices every strike of a ladder from one distribution. `strikes` must be
// in ascending order. The result is monotone by construction: p_above and
// fair never rise as the strike rises, so the fair values cannot imply a
// negative probability between two rungs. Params must pass validate().
std::vector<StrikeFair> price_ladder(const ModelParams& p, std::span<const StrikeE4> strikes);

// The distribution functions, exposed for tests.
double normal_cdf(double x);
double student_t_cdf(double t, double df);

}  // namespace mm
