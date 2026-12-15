// The controller cameras' frame period, measured from XRService's exposure times. It is
// 1/30 s by default and 30 ms when the cameras avoid the flicker of 50 Hz lights.
#pragma once
#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace nt {
// starts: exposure start times in seconds, oldest first. Empty until the newest ones agree.
inline std::optional<double> camera_cadence(const std::vector<double>& starts) {
    constexpr size_t wanted = 12, enough = 8;
    constexpr double tolerance = 100e-6, snap = 20e-6;
    std::vector<double> gaps;
    for (size_t i = starts.size(); i > 1 && gaps.size() < wanted; --i) gaps.push_back(starts[i - 1] - starts[i - 2]);
    if (gaps.size() < enough) return {};
    auto sorted = gaps;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    const double median = sorted[sorted.size() / 2];
    double sum = 0;
    size_t agreeing = 0;
    for (double gap : gaps) {
        if (std::abs(gap - median) > tolerance) continue;
        sum += gap;
        ++agreeing;
    }
    const double period = agreeing ? sum / agreeing : 0;
    if (agreeing < enough || !(period >= .005 && period <= .5)) return {};
    for (double known : {1 / 30.0, .03})
        if (std::abs(period - known) < snap) return known;
    return period;
}
inline int led_period(double cadence) { return static_cast<int>(std::nearbyint(cadence * 1e6)); }
}
