#include "core/ladder_model.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace mm {

std::optional<std::string> validate(const ModelParams& p) {
    if (p.event.empty()) {
        return "no event";
    }
    if (p.strikes.empty()) {
        return "no strikes";
    }
    for (std::size_t i = 0; i < p.strikes.size(); ++i) {
        const StrikeForecast& s = p.strikes[i];
        if (i > 0 && s.strike <= p.strikes[i - 1].strike) {
            return "strikes must be strictly ascending";
        }
        if (!std::isfinite(s.p_above) || s.p_above < 0 || s.p_above > 1) {
            return "p_above must be a probability";
        }
        if (!std::isfinite(s.c)) {
            return "c must be finite";
        }
    }
    if (!std::isfinite(p.fitted_lo_c) || !std::isfinite(p.fitted_hi_c) ||
        p.fitted_lo_c > p.fitted_hi_c) {
        return "the fitted range must be finite, low end first";
    }
    if (p.calibration_error.empty()) {
        return "no calibration error";
    }
    for (std::size_t i = 0; i < p.calibration_error.size(); ++i) {
        const CalibrationPoint& e = p.calibration_error[i];
        if (i > 0 && e.c <= p.calibration_error[i - 1].c) {
            return "calibration error thresholds must be strictly ascending";
        }
        if (!std::isfinite(e.c) || !std::isfinite(e.mae) || e.mae < 0 || e.mae > 1) {
            return "calibration error must be a probability at a finite c";
        }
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

std::vector<double> non_increasing(std::span<const double> y) {
    // Blocks of pooled values: (mean, count). Each new value starts a block;
    // while the last block's mean exceeds the one before it (a rise), the
    // two are pooled.
    std::vector<std::pair<double, std::size_t>> blocks;
    for (double v : y) {
        blocks.emplace_back(v, 1);
        while (blocks.size() > 1 && blocks.back().first > blocks[blocks.size() - 2].first) {
            const auto [m2, n2] = blocks.back();
            blocks.pop_back();
            auto& [m1, n1] = blocks.back();
            m1 = (m1 * static_cast<double>(n1) + m2 * static_cast<double>(n2)) /
                 static_cast<double>(n1 + n2);
            n1 += n2;
        }
    }
    std::vector<double> out;
    out.reserve(y.size());
    for (const auto& [m, n] : blocks) {
        out.insert(out.end(), n, m);
    }
    return out;
}

double calibration_error_at(const ModelParams& p, double c) {
    const auto& g = p.calibration_error;
    if (c <= g.front().c) {
        return g.front().mae;
    }
    if (c >= g.back().c) {
        return g.back().mae;
    }
    const auto hi = std::upper_bound(g.begin(), g.end(), c,
                                     [](double x, const CalibrationPoint& e) { return x < e.c; });
    const auto lo = hi - 1;
    const double w = (c - lo->c) / (hi->c - lo->c);
    return lo->mae + w * (hi->mae - lo->mae);
}

const char* to_string(NoFair why) {
    switch (why) {
        case NoFair::kNone:
            return "none";
        case NoFair::kNoForecast:
            return "no_forecast";
        case NoFair::kOutsideFittedRange:
            return "outside_fitted_range";
    }
    return "?";
}

std::vector<StrikeFair> price_ladder(const ModelParams& p, std::span<const StrikeE4> strikes) {
    if (auto err = validate(p)) {
        throw std::invalid_argument("price_ladder: " + *err);
    }
    if (!std::is_sorted(strikes.begin(), strikes.end())) {
        throw std::invalid_argument("price_ladder: strikes must be ascending");
    }
    std::vector<double> raw;
    raw.reserve(p.strikes.size());
    for (const StrikeForecast& s : p.strikes) {
        raw.push_back(s.p_above);
    }
    const std::vector<double> fit = non_increasing(raw);
    auto bps = [](double prob) { return static_cast<Price>(std::lround(prob * kMaxPrice)); };

    std::vector<StrikeFair> out;
    out.reserve(strikes.size());
    for (StrikeE4 k : strikes) {
        StrikeFair f;
        f.strike = k;
        const auto it =
            std::lower_bound(p.strikes.begin(), p.strikes.end(), k,
                             [](const StrikeForecast& s, StrikeE4 x) { return s.strike < x; });
        if (it == p.strikes.end() || it->strike != k) {
            f.why = NoFair::kNoForecast;
            out.push_back(f);
            continue;
        }
        const auto i = static_cast<std::size_t>(it - p.strikes.begin());
        f.c = it->c;
        f.p_raw = it->p_above;
        f.p_above = fit[i];
        f.fair = bps(f.p_above);
        f.moved = f.fair - bps(f.p_raw);
        f.calibration_error = calibration_error_at(p, f.c);
        if (f.c < p.fitted_lo_c || f.c > p.fitted_hi_c) {
            f.why = NoFair::kOutsideFittedRange;
        }
        out.push_back(f);
    }
    return out;
}

}  // namespace mm
