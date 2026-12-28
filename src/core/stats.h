#pragma once

#include <algorithm>
#include <cmath>
#include <span>

// Summary statistics of a sample set. Header-only, no allocation.
struct Stats
{
    double min = 0.0;
    double max = 0.0;
    double mean = 0.0;
    double median = 0.0;
    double stddev = 0.0; // population standard deviation
};

// Reorders v (std::nth_element) to find the median, so pass a scratch copy you may shuffle.
// Even count: mean of the two middle values. Empty span: all zero.
[[nodiscard]] inline Stats StatsOf(std::span<double> samples) noexcept
{
    if (samples.empty())
    {
        return {};
    }
    Stats stats{.min = samples[0], .max = samples[0]};
    double sum = 0.0;
    for (const double x : samples)
    {
        stats.min = std::min(stats.min, x);
        stats.max = std::max(stats.max, x);
        sum += x;
    }
    stats.mean = sum / static_cast<double>(samples.size());
    double sum_squares = 0.0;
    for (const double x : samples)
    {
        sum_squares += (x - stats.mean) * (x - stats.mean);
    }
    stats.stddev = std::sqrt(sum_squares / static_cast<double>(samples.size()));
    const auto mid = samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2);
    std::nth_element(samples.begin(), mid, samples.end());
    stats.median = *mid;
    if (samples.size() % 2 == 0)
    {
        stats.median = (stats.median + *std::max_element(samples.begin(), mid)) / 2.0; // lower middle = max of the left half
    }
    return stats;
}
