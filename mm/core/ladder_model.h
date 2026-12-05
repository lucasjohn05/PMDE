#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/types.h"

namespace mm {

// The gas model's forecast for one strike (docs/model-params.md): the
// probability that V, AAA's national average for the event's date, ends
// above the strike. `c` is the strike minus yesterday's value, in cents:
// the threshold the model actually forecast. These are the only
// floating-point numbers in ladder-mm that stand for anything price-like,
// and they are probabilities and gas prices, not contract prices.
struct StrikeForecast {
    StrikeE4 strike = 0;
    double c = 0;
    double p_above = 0;
};

// The model's walk-forward calibration error at threshold c, in
// probability units (0.02 = 2c).
struct CalibrationPoint {
    double c = 0;
    double mae = 0;
};

// The model params file: the gas model's per-strike probabilities for one
// event, the range of thresholds where its regressions are fitted to the
// day's inputs, and its calibration error per threshold.
struct ModelParams {
    std::string event;                    // e.g. KXAAAGASD-26DEC05
    TimeMs as_of = 0;                     // when the probabilities were written
    std::string source;                   // who wrote them, for the log
    std::vector<StrikeForecast> strikes;  // ascending strike
    double fitted_lo_c = 0;               // the fitted range of c, cents, inclusive
    double fitted_hi_c = 0;
    std::vector<CalibrationPoint> calibration_error;  // ascending c
};

// Why params cannot be used, or nullopt if they can.
std::optional<std::string> validate(const ModelParams& p);

// Why params are too old (or too new) for the session that opens at
// session_open, or nullopt if they are fresh. Fresh means made on or after
// 00:00 UTC of the session's opening day, and not after `now`. The previous
// day's session opened the day before, so its file fails.
std::optional<std::string> params_stale(const ModelParams& p, TimeMs session_open, TimeMs now);

// Isotonic regression by pool adjacent violators, equal weights: the
// non-increasing sequence closest to `y` in squared error. Each run of
// values that rises is replaced by its mean.
std::vector<double> non_increasing(std::span<const double> y);

// The calibration error at threshold c: linear between the file's points,
// flat beyond its ends.
double calibration_error_at(const ModelParams& p, double c);

// Why a rung has no fair value to quote around.
enum class NoFair {
    kNone,                // it has one
    kNoForecast,          // the model gave no probability for this strike
    kOutsideFittedRange,  // c is outside the fitted range: a base rate, not a forecast
};
const char* to_string(NoFair why);

struct StrikeFair {
    StrikeE4 strike = 0;
    NoFair why = NoFair::kNone;
    double c = 0;
    double p_raw = 0;              // the model's probability, as written
    double p_above = 0;            // after the isotonic fit
    Price fair = 0;                // p_above in bps, rounded to nearest
    Price moved = 0;               // fair minus p_raw in bps: what the fit moved it by
    double calibration_error = 0;  // at c
    bool quotable() const { return why == NoFair::kNone; }
};

// Fair values for the rungs at `strikes` (ascending). The model's
// probabilities, over all the strikes it gave, are first made
// non-increasing in the strike by isotonic regression, so no two fair
// values imply a negative probability between rungs. A rung is quotable
// only if the model gave its strike and its c is inside the fitted range.
// Params must pass validate().
std::vector<StrikeFair> price_ladder(const ModelParams& p, std::span<const StrikeE4> strikes);

}  // namespace mm
